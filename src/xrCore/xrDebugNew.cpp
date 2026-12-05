#include "stdafx.h"
#pragma hdrstop

#include "xrdebug.h"
#include "os_clipboard.h"
#include "raylink_version.h" // the crash dialogs name the engine and its build
#include "gpu_device_lost.h" // RayLink: why a D3D device was lost (xrDebug::set_device_lost_note)

#include <sal.h>
#include <dxerr.h>

#pragma warning(push)
#pragma warning(disable:4995)
#include <malloc.h>
#include <direct.h>
#pragma warning(pop)

#include "../build_config_defines.h"

extern bool shared_str_initialized;

#ifdef __BORLANDC__
# include "d3d9.h"
# include "d3dx9.h"
# include "D3DX_Wrapper.h"
# pragma comment(lib,"EToolsB.lib")
# define DEBUG_INVOKE DebugBreak()
static BOOL bException = TRUE;
# define USE_BUG_TRAP
#else
#ifndef NO_BUG_TRAP
# define USE_BUG_TRAP
#endif //-!NO_BUG_TRAP
# define DEBUG_INVOKE __asm int 3
static BOOL bException = FALSE;
#endif

#ifndef USE_BUG_TRAP
# include <exception>
#endif

#ifndef _M_AMD64
# ifndef __BORLANDC__
# pragma comment(lib,"dxerr.lib")
# endif
#endif

#include <dbghelp.h> // MiniDump flags
#include "crash_report.h"

#ifdef USE_BUG_TRAP
# include <BugTrap/source/BugTrap.h> // for BugTrap functionality
#ifndef __BORLANDC__
# pragma comment(lib,"BugTrap.lib") // Link to ANSI DLL
#else
# pragma comment(lib,"BugTrapB.lib") // Link to ANSI DLL
#endif
#endif // USE_BUG_TRAP

#include <new.h> // for _set_new_mode
#include <signal.h> // for signals

#ifdef NO_BUG_TRAP //DEBUG
# define USE_OWN_ERROR_MESSAGE_WINDOW
#else
# define USE_OWN_MINI_DUMP
#endif //-NO_BUG_TRAP //DEBUG

XRCORE_API xrDebug Debug;

static bool error_after_dialog = false;

namespace crash_saving
{
    void (*save_impl)() = nullptr;
	BOOL enabled = TRUE;

    void save()
    {
        if (enabled && save_impl != nullptr)
        {
            (*save_impl)();
        }
    }
}

// demonized: print stack trace
#include <Windows.h>
#include "mezz_stringbuffer.h"
#include "../3rd party/stackwalker/include/StackWalker.h"
#include <psapi.h> // Anomaly Coop: GetProcessMemoryInfo (K32GetProcessMemoryInfo in kernel32, _WIN32_WINNT is Windows 7)
#include <chrono>
#include <mutex>

// Anomaly Coop: "<module file name>+0x<offset>" of an address, "0x<address>" outside any module.
// Fixed buffers, no allocation: the unhandled exception filter calls it too. GetModuleFileNameA may wait for the loader lock
// when another thread holds it (as the symbol engine of the stack trace below does anyway).
static void describe_code_address(const void* address, LPSTR out, size_t out_size)
{
	MEMORY_BASIC_INFORMATION mbi;
	char path[MAX_PATH];
	if (address != nullptr && VirtualQuery(address, &mbi, sizeof(mbi)) == sizeof(mbi) && mbi.Type == MEM_IMAGE &&
		mbi.AllocationBase != nullptr)
	{
		const DWORD length = GetModuleFileNameA(static_cast<HMODULE>(mbi.AllocationBase), path, sizeof(path));
		if (length != 0 && length < sizeof(path))
		{
			LPCSTR name = path;
			for (LPCSTR c = path; *c; ++c)
				if (*c == '\\' || *c == '/')
					name = c + 1;
			_snprintf_s(out, out_size, _TRUNCATE, "%s+0x%llX", name,
				static_cast<unsigned long long>(static_cast<const char*>(address) - static_cast<const char*>(mbi.AllocationBase)));
			return;
		}
	}
	_snprintf_s(out, out_size, _TRUNCATE, "0x%p", address);
}

class xr_StackWalker : public StackWalker {
public:
    xr_StackWalker() : StackWalker(StackWalker::StackWalkOptions::RetrieveSymbol
        | StackWalker::StackWalkOptions::RetrieveLine
        | StackWalker::StackWalkOptions::SymBuildPath
    ) {}
protected:
    // Anomaly Coop: the players have no PDB, and OnOutput below drops every frame without a file and a line, which left a report
    // with an empty stack. Such a frame is printed as module+0xOFFSET, with the symbol when an export named it; a frame with a
    // file and a line goes the stock way, unchanged.
    virtual void OnCallstackEntry(CallstackEntryType eType, CallstackEntry& entry) {
        if (eType != lastEntry && entry.offset != 0 && entry.lineFileName[0] == 0) {
            char where[MAX_PATH + 32];
            describe_code_address(reinterpret_cast<const void*>(entry.offset), where, sizeof(where));
            LPCSTR name = entry.undFullName[0] ? entry.undFullName : (entry.undName[0] ? entry.undName : entry.name);
            if (name[0])
                Msg("%s (%.200s)", where, name);
            else
                Msg("%s", where);
            return;
        }
        StackWalker::OnCallstackEntry(eType, entry);
    }
    virtual void OnOutput(LPCSTR szText) {
        std::string s = szText;
        std::string sLowered = s;
        toLowerCase(sLowered);
        if (sLowered.find(".dll") != std::string::npos) return;
        if (sLowered.find(".drv") != std::string::npos) return;
        if (sLowered.find("__scrt_common_main_seh") != std::string::npos) return;
        if (s.find("ERROR: SymGetSymFromAddr64") != std::string::npos) return;
        if (s.find("ERROR: SymGetLineFromAddr64") != std::string::npos) return;
        if (sLowered.find("filename not available") != std::string::npos) return;
        if (sLowered.find("function-name not available") != std::string::npos) return;
        trim(s);
        Msg("%s", s.c_str());
    }
};
static bool no_dialog(); // Anomaly Coop: below, by silent_fatal_begin

extern void printLuaStack();
// Anomaly Coop: DbgHelp is single-threaded, so one walk runs at a time, under the one lock of this function. It is recursive and
// bounded because the crash handler calls this too: on the thread whose walk failed inside DbgHelp (re-entry), or while the
// thread that holds it waits for something the crashing thread holds (the log). After the bound the walk goes on without it.
void LogStackTrace(LPCSTR header, bool printStack)
{
	if (!shared_str_initialized)
		return;

	static std::recursive_timed_mutex* const walk_lock = new std::recursive_timed_mutex(); // never freed: a crash at exit uses it
	std::unique_lock<std::recursive_timed_mutex> one_walk(*walk_lock, std::defer_lock);
	one_walk.try_lock_for(std::chrono::seconds(2));

    if (header)
	    Msg("%s", header);

    if (printStack) {
        printLuaStack();
        Msg("\n");
        auto s = xr_StackWalker();
        s.ShowCallstack();
    }
}

void xrDebug::gather_info(const char* expression, const char* description, const char* argument0, const char* argument1,
                          const char* file, int line, const char* function, LPSTR assertion_info,
                          u32 const assertion_info_size)
{
	if (!expression)
		expression = "<no expression>";
	LPSTR buffer_base = assertion_info;
	LPSTR buffer = assertion_info;
	int assertion_size = (int)assertion_info_size;
	LPCSTR endline = "\n";
	LPCSTR prefix = "[error]";
	bool extended_description = (description && !argument0 && strchr(description, '\n'));
	for (int i = 0; i < 2; ++i)
	{
		if (!i)
			buffer += xr_sprintf(buffer, assertion_size - u32(buffer - buffer_base), "%sFATAL ERROR%s%s", endline,
			                     endline, endline);
		buffer += xr_sprintf(buffer, assertion_size - u32(buffer - buffer_base), "%sExpression    : %s%s", prefix,
		                     expression, endline);
		buffer += xr_sprintf(buffer, assertion_size - u32(buffer - buffer_base), "%sFunction      : %s%s", prefix,
		                     function, endline);
		buffer += xr_sprintf(buffer, assertion_size - u32(buffer - buffer_base), "%sFile          : %s%s", prefix, file,
		                     endline);
		buffer += xr_sprintf(buffer, assertion_size - u32(buffer - buffer_base), "%sLine          : %d%s", prefix, line,
		                     endline);

		if (extended_description)
		{
			buffer += xr_sprintf(buffer, assertion_size - u32(buffer - buffer_base), "%s%s%s", endline, description,
			                     endline);
			if (argument0)
			{
				if (argument1)
				{
					buffer += xr_sprintf(buffer, assertion_size - u32(buffer - buffer_base), "%s%s", argument0,
					                     endline);
					buffer += xr_sprintf(buffer, assertion_size - u32(buffer - buffer_base), "%s%s", argument1,
					                     endline);
				}
				else
					buffer += xr_sprintf(buffer, assertion_size - u32(buffer - buffer_base), "%s%s", argument0,
					                     endline);
			}
		}
		else
		{
			buffer += xr_sprintf(buffer, assertion_size - u32(buffer - buffer_base), "%sDescription   : %s%s", prefix,
			                     description, endline);
			if (argument0)
			{
				if (argument1)
				{
					buffer += xr_sprintf(buffer, assertion_size - u32(buffer - buffer_base), "%sArgument 0    : %s%s",
					                     prefix, argument0, endline);
					buffer += xr_sprintf(buffer, assertion_size - u32(buffer - buffer_base), "%sArgument 1    : %s%s",
					                     prefix, argument1, endline);
				}
				else
					buffer += xr_sprintf(buffer, assertion_size - u32(buffer - buffer_base), "%sArguments     : %s%s",
					                     prefix, argument0, endline);
			}
		}

		buffer += xr_sprintf(buffer, assertion_size - u32(buffer - buffer_base), "%s", endline);
		if (!i)
		{
			if (shared_str_initialized)
			{
				Msg("%s", assertion_info);
				xrLogger::FlushLog();
			}
			buffer = assertion_info;
			endline = "\r\n";
			prefix = "";
		}
	}

#ifdef USE_MEMORY_MONITOR
    memory_monitor::flush_each_time(true);
    memory_monitor::flush_each_time(false);
#endif //-USE_MEMORY_MONITOR

	// Anomaly Coop: with the launcher's key the debugger is its watcher (it answers DebugBreak "handled" and shows nothing), not a
	// developer at a call stack: the stack goes into the log as with no debugger.
	if ((!IsDebuggerPresent() || no_dialog()) && !strstr(GetCommandLine(), "-no_call_stack_assert"))
	{
		if (shared_str_initialized)
			Msg("stack trace:\n");

        LogStackTrace(nullptr, true);

#ifdef USE_OWN_ERROR_MESSAGE_WINDOW
		buffer += xr_sprintf(buffer, assertion_size - u32(buffer - buffer_base), "stack trace:%s%s", endline, endline);
#endif //-USE_OWN_ERROR_MESSAGE_WINDOW

		//        BuildStackTrace();

		//        for (int i = 2; i < g_stackTraceCount; ++i)
		//        {
		//            if (shared_str_initialized)
		//                Msg("%s", g_stackTrace[i]);
		//
		//#ifdef USE_OWN_ERROR_MESSAGE_WINDOW
		//            buffer += xr_sprintf(buffer, assertion_size - u32(buffer - buffer_base), "%s%s", g_stackTrace[i], endline);
		//#endif //-USE_OWN_ERROR_MESSAGE_WINDOW
		//        }

		if (shared_str_initialized)
			xrLogger::FlushLog();

		if (!m_silent_fatal) // Anomaly Coop
			os_clipboard::copy_to_clipboard(assertion_info);
	}
}

// Anomaly Coop: xrDebug::set_silent_fatal. Whatever the crash broke, the process does not stay: the crash handlers and the
// stack walker below can hang on a lock the crashed thread holds, and the host's process waits for this one to die.
static DWORD WINAPI silent_fatal_watchdog(LPVOID ms)
{
	Sleep(DWORD(UINT_PTR(ms)));
	TerminateProcess(GetCurrentProcess(), 3);
	return 0;
}

// Anomaly Coop: no dialog of ours. A map server (set_silent_fatal) has nobody at its screen. The launcher starts every game with the
// key: its window shows the error, and that player keeps his crash save and his clipboard.
static bool no_dialog()
{
	return Debug.silent_fatal() || strstr(GetCommandLine(), "-silent_error_mode");
}

static void silent_fatal_begin()
{
	static volatile LONG started = 0;
	if (!no_dialog() || InterlockedExchange(&started, 1))
		return;
	// The log goes out on this thread: TerminateProcess would cut off the log's own, and the launcher reads the error there
	xrLogger::SetImmediateMode(true);
	const UINT_PTR ms = Debug.silent_fatal() ? 30000 : 180000; // a player's crash save comes first, a long one on a big game
	CreateThread(NULL, 0, silent_fatal_watchdog, LPVOID(ms), 0, NULL);
}

void xrDebug::set_silent_fatal()
{
	m_silent_fatal = true;
	// The system's own dialogs too: a DLL that does not load, a fault that never reaches our filter (a corrupted heap, a fast fail)
	const UINT mode = SetErrorMode(0);
	SetErrorMode(mode | SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
}

void xrDebug::do_exit(const std::string& message)
{
	silent_fatal_begin();
	// Anomaly Coop: CHECK_OR_EXIT is a crash too (a broken save, a missing level file): the crash handlers run as on
	// every other crash path (a co-op session lets its link go at once, the console dumps its variables).
	if (handler)
		handler();
	if (m_silent_fatal && shared_str_initialized)
		Msg("! FATAL: %s", message.c_str());
	else if (shared_str_initialized) // with the dialog too: the log is the only record a process stopped from outside leaves
		Msg("FATAL ERROR\n\n[error]Description   : %s\n", message.c_str()); // what the launcher's window reads
	xrLogger::FlushLog();
	if (!no_dialog())
		MessageBox(NULL, message.c_str(), RAYLINK_ENGINE_VERSION " - Error", MB_OK | MB_ICONERROR | MB_SYSTEMMODAL);
	TerminateProcess(GetCurrentProcess(), 1);
}

#ifdef NO_BUG_TRAP
//AVO: simplified function
// The fatal error being reported (xrDebug::backend's text), for an exception while it's reported: the report names it
static const char* s_fatal_in_progress = nullptr;

void xrDebug::backend(const char* expression, const char* description, const char* argument0, const char* argument1,
                      const char* file, int line, const char* function, bool& ignore_always)
{
	silent_fatal_begin();

	// Anomaly Coop: the crash handlers before the crash save. That save is a level save, and its hook armed the co-op
	// link hold again (coop::on_blocking_work) while the handler that releases the hold for good had not run yet.
	if (handler)
		handler();

    // we save first
    if (!m_silent_fatal) // Anomaly Coop: the world is the host's, a map server saves nothing
        crash_saving::save();
    
	static xrCriticalSection CS
#ifdef PROFILE_CRITICAL_SECTIONS
        (MUTEX_PROFILE_ID(xrDebug::backend))
#endif //-PROFILE_CRITICAL_SECTIONS
		;

	CS.Enter();

	string4096 assertion_info;
	assertion_info[0] = 0;
	s_fatal_in_progress = assertion_info;

	gather_info(expression, description, argument0, argument1, file, line, function, assertion_info,
	            sizeof(assertion_info));

	LPCSTR endline = "\r\n";
	LPSTR buffer = assertion_info + xr_strlen(assertion_info);
	buffer += xr_sprintf(buffer, sizeof(assertion_info) - u32(buffer - &assertion_info[0]),
	                     "%sPress OK to abort execution%s", endline, endline);

	xrLogger::FlushLog();

	// The report: the cause, both stacks, the log's end (the log itself is overwritten at the next start)
	if (shared_str_initialized)
	{
		LPCSTR report = crash_report::write(assertion_info, nullptr);
		if (report[0])
			buffer += xr_sprintf(buffer, sizeof(assertion_info) - u32(buffer - &assertion_info[0]),
			                     "%sCrash report: %s%s", endline, report, endline);
	}

    if (IsDebuggerPresent())
        DebugBreak();

	// Anomaly Coop: the log has it all, gather_info wrote it. The key too: a process that crashes before the session set the flag holds
	// a dialog nobody sits in front of
	if (no_dialog())
		TerminateProcess(GetCurrentProcess(), 1);

	ShowCursor(true);
	ShowWindow(GetActiveWindow(), SW_FORCEMINIMIZE);
	MessageBox(
		NULL,
		assertion_info,
		RAYLINK_ENGINE_VERSION " - Fatal Error",
		MB_OK | MB_ICONERROR | MB_SYSTEMMODAL
	);

	CS.Leave();

	TerminateProcess(GetCurrentProcess(), 1);
}

//-AVO
#else
void xrDebug::backend(const char* expression, const char* description, const char* argument0, const char* argument1, const char* file, int line, const char* function, bool& ignore_always)
{
    static xrCriticalSection CS
#ifdef PROFILE_CRITICAL_SECTIONS
        (MUTEX_PROFILE_ID(xrDebug::backend))
#endif // PROFILE_CRITICAL_SECTIONS
        ;

    CS.Enter();

    error_after_dialog = true;

    string4096 assertion_info;

    gather_info(expression, description, argument0, argument1, file, line, function, assertion_info, sizeof(assertion_info));

#ifdef USE_OWN_ERROR_MESSAGE_WINDOW
    LPCSTR endline = "\r\n";
    LPSTR buffer = assertion_info + xr_strlen(assertion_info);
    buffer += xr_sprintf(buffer, sizeof(assertion_info) - u32(buffer - &assertion_info[0]), "%sPress CANCEL to abort execution%s", endline, endline);

    buffer += xr_sprintf(buffer, sizeof(assertion_info) - u32(buffer - &assertion_info[0]), "Press TRY AGAIN to continue execution%s", endline);
    buffer += xr_sprintf(buffer, sizeof(assertion_info) - u32(buffer - &assertion_info[0]), "Press CONTINUE to continue execution and ignore all the errors of this type%s%s", endline, endline);
#endif // USE_OWN_ERROR_MESSAGE_WINDOW

    if (handler)
        handler();

    if (get_on_dialog())
        get_on_dialog() (true);

    FlushLog();

#ifdef XRCORE_STATIC
    MessageBox (NULL,assertion_info,"X-Ray error",MB_OK|MB_ICONERROR|MB_SYSTEMMODAL);
#else
# ifdef USE_OWN_ERROR_MESSAGE_WINDOW
    ShowCursor(true);
    ShowWindow(GetActiveWindow(), SW_FORCEMINIMIZE);
    int result =
        MessageBox(
        GetTopWindow(NULL),
        assertion_info,
        "Fatal Error",
        /*MB_CANCELTRYCONTINUE*/MB_OK | MB_ICONERROR | /*MB_SYSTEMMODAL |*/ MB_DEFBUTTON1 | MB_SETFOREGROUND
        );

    switch (result)
    {
    case IDCANCEL:
    {
# ifdef USE_BUG_TRAP
        BT_SetUserMessage(assertion_info);
# endif // USE_BUG_TRAP
        DEBUG_INVOKE;
        break;
    }
    case IDTRYAGAIN:
    {
        error_after_dialog = false;
        break;
    }
    case IDCONTINUE:
    {
        error_after_dialog = false;
        ignore_always = true;
        break;
    }
    case IDOK:
    {
        FlushLog();
        TerminateProcess(GetCurrentProcess(), 1);
    }
    default:
        DEBUG_INVOKE;
    }
# else // USE_OWN_ERROR_MESSAGE_WINDOW
# ifdef USE_BUG_TRAP
    BT_SetUserMessage (assertion_info);
# endif // USE_BUG_TRAP
    DEBUG_INVOKE;
# endif // USE_OWN_ERROR_MESSAGE_WINDOW
#endif

    if (get_on_dialog())
        get_on_dialog() (false);

    CS.Leave();
}
#endif

LPCSTR xrDebug::error2string(long code)
{
	char* result = 0;
	static string1024 desc_storage;

#ifdef _M_AMD64
#else
	WCHAR err_result[1024];
    DXGetErrorDescription(code,err_result,sizeof(err_result));
	wcstombs(result, err_result, sizeof(err_result));
#endif
	if (0 == result)
	{
		const DWORD written = FormatMessage(FORMAT_MESSAGE_FROM_SYSTEM, 0, code, 0, desc_storage, sizeof(desc_storage) - 1, 0);
		result = desc_storage;
		// RayLink: a lost D3D device says why, on the description's own line (the renderer's note,
		// set_device_lost_note). Every other code, and a lost device with no note to ask, keeps the system's text as it was.
		char note[256];
		if (device_lost_note_of(code, note, sizeof(note)))
		{
			if (0 == written) // no system text: the code's name, not what the buffer held before
				xr_gpu::reason_text(code, desc_storage, sizeof(desc_storage));
			xr_gpu::append_before_line_end(desc_storage, sizeof(desc_storage), note);
		}
	}
	return result;
}

// RayLink: xrDebug::set_device_lost_note. The renderer's thread sets and clears it, a crash on any
// thread reads it: a pointer-sized store, volatile so every read goes to memory.
static device_lost_note* volatile s_device_lost_note = nullptr;

void xrDebug::set_device_lost_note(device_lost_note* note)
{
	s_device_lost_note = note;
}

// SEH only, no C++ object in this function: a driver that faults on its lost device costs the note, not the FATAL that asked.
static bool call_device_lost_note(device_lost_note* note, long code, char* out, unsigned int out_size)
{
	__try
	{
		return note(code, out, out_size);
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return false;
	}
}

bool xrDebug::device_lost_note_of(long code, char* out, unsigned int out_size)
{
	if (!out || !out_size)
		return false;
	out[0] = 0;
	device_lost_note* const note = s_device_lost_note;
	if (!note || !xr_gpu::is_device_lost(code))
		return false;
	const bool written = call_device_lost_note(note, code, out, out_size);
	out[out_size - 1] = 0;
	if (!written)
		out[0] = 0;
	return written && out[0] != 0;
}

void xrDebug::error(long hr, const char* expr, const char* file, int line, const char* function, bool& ignore_always)
{
	backend(expr, error2string(hr), 0, 0, file, line, function, ignore_always);
}

void xrDebug::error(long hr, const char* expr, const char* e2, const char* file, int line, const char* function,
                    bool& ignore_always)
{
	backend(expr, error2string(hr), e2, 0, file, line, function, ignore_always);
}

void xrDebug::fail(const char* e1, const char* file, int line, const char* function, bool& ignore_always)
{
	backend(e1, "assertion failed", 0, 0, file, line, function, ignore_always);
}

void xrDebug::fail(const char* e1, const std::string& e2, const char* file, int line, const char* function,
                   bool& ignore_always)
{
	backend(e1, e2.c_str(), 0, 0, file, line, function, ignore_always);
}

void xrDebug::fail(const char* e1, const char* e2, const char* file, int line, const char* function,
                   bool& ignore_always)
{
	backend(e1, e2, 0, 0, file, line, function, ignore_always);
}

void xrDebug::fail(const char* e1, const char* e2, const char* e3, const char* file, int line, const char* function,
                   bool& ignore_always)
{
	backend(e1, e2, e3, 0, file, line, function, ignore_always);
}

void xrDebug::fail(const char* e1, const char* e2, const char* e3, const char* e4, const char* file, int line,
                   const char* function, bool& ignore_always)
{
	backend(e1, e2, e3, e4, file, line, function, ignore_always);
}

bool ignore_verify = true;

//AVO: print, dont crash
void xrDebug::soft_fail(LPCSTR e1, LPCSTR file, int line, LPCSTR function)
{
	if (!ignore_verify)
	Msg("! VERIFY_FAILED: %s[%d] {%s}  %s", file, line, function, e1);
}

void xrDebug::soft_fail(LPCSTR e1, const std::string& e2, LPCSTR file, int line, LPCSTR function)
{
	if (!ignore_verify)
	Msg("! VERIFY_FAILED: %s[%d] {%s}  %s %s", file, line, function, e1, e2.c_str());
}

void xrDebug::soft_fail(LPCSTR e1, LPCSTR e2, LPCSTR file, int line, LPCSTR function)
{
	if (!ignore_verify)
	Msg("! VERIFY_FAILED: %s[%d] {%s}  %s %s", file, line, function, e1, e2);
}

void xrDebug::soft_fail(LPCSTR e1, LPCSTR e2, LPCSTR e3, LPCSTR file, int line, LPCSTR function)
{
	if (!ignore_verify)
	Msg("! VERIFY_FAILED: %s[%d] {%s}  %s %s %s", file, line, function, e1, e2, e3);
}

void xrDebug::soft_fail(LPCSTR e1, LPCSTR e2, LPCSTR e3, LPCSTR e4, LPCSTR file, int line, LPCSTR function)
{
	if (!ignore_verify)
	Msg("! VERIFY_FAILED: %s[%d] {%s}  %s %s %s %s", file, line, function, e1, e2, e3, e4);
}

void xrDebug::soft_fail(LPCSTR e1, LPCSTR e2, LPCSTR e3, LPCSTR e4, LPCSTR e5, LPCSTR file, int line, LPCSTR function)
{
	if (!ignore_verify)
	Msg("! VERIFY_FAILED: %s[%d] {%s}  %s %s %s %s %s", file, line, function, e1, e2, e3, e4, e5);
}

//-AVO

void __cdecl xrDebug::fatal(const char* file, int line, const char* function, const char* F, ...)
{
	string1024 buffer;

	va_list p;
	va_start(p, F);
	vsprintf(buffer, F, p);
	va_end(p);

	bool ignore_always = true;

	backend(nullptr, "fatal error", buffer, 0, file, line, function, ignore_always);
}

typedef void (*full_memory_stats_callback_type)(bool);
XRCORE_API full_memory_stats_callback_type g_full_memory_stats_callback = 0;

int out_of_memory_handler(size_t size)
{
	Msg("* [x-ray]: OOM requesting %lld bytes", size);

	if (g_full_memory_stats_callback)
		g_full_memory_stats_callback(true);
	else
	{
		Memory.mem_compact();
		size_t process_heap = Memory.mem_usage();
        u32 eco_strings_count = 0;
        u32 eco_strings_unique_count = 0;
		int eco_strings = (int)g_pStringContainer->stat_economy(eco_strings_count, eco_strings_unique_count);
		int eco_smem = (int)g_pSharedMemoryContainer->stat_economy();
		Msg("* [x-ray]: process heap[%llu K]", process_heap / 1024);
		Msg("* [x-ray]: strings: memory[%ld K], count[%lu], unique[%lu]", eco_strings / 1024, eco_strings_count, eco_strings_unique_count);
		Msg("* [x-ray]: shared: memory[%ld K]", eco_smem);
	}

	Debug.fatal(DEBUG_INFO, "Out of memory. Memory request: %lld K", size / 1024);
	return 1;
}

extern LPCSTR log_name();

XRCORE_API string_path g_bug_report_file;

void CALLBACK PreErrorHandler(INT_PTR)
{
#ifdef USE_BUG_TRAP
    if (!xr_FS || !FS.m_Flags.test(CLocatorAPI::flReady))
        return;

    string_path log_folder;

    __try
    {
        FS.update_path(log_folder, "$logs$", "");
        if ((log_folder[0] != '\\') && (log_folder[1] != ':'))
        {
            string256 current_folder;
            _getcwd(current_folder, sizeof(current_folder));

            string256 relative_path;
            xr_strcpy(relative_path, sizeof(relative_path), log_folder);
            strconcat(sizeof(log_folder), log_folder, current_folder, "\\", relative_path);
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        xr_strcpy(log_folder, sizeof(log_folder), "logs");
    }

    string_path temp;
    strconcat(sizeof(temp), temp, log_folder, log_name());
    BT_AddLogFile(temp);

    if (*g_bug_report_file)
        BT_AddLogFile(g_bug_report_file);

    BT_SaveSnapshot(0);
#endif // USE_BUG_TRAP
}

#ifdef USE_BUG_TRAP
void SetupExceptionHandler(const bool& dedicated)
{
	UINT prevMode = SetErrorMode(SEM_NOGPFAULTERRORBOX);
	SetErrorMode(prevMode|SEM_NOGPFAULTERRORBOX);
    BT_InstallSehFilter();
#if 1//ndef USE_OWN_ERROR_MESSAGE_WINDOW
    if (!dedicated && !strstr(GetCommandLine(), "-silent_error_mode"))
        BT_SetActivityType(BTA_SHOWUI);
    else
        BT_SetActivityType(BTA_SAVEREPORT);
#else // USE_OWN_ERROR_MESSAGE_WINDOW
    BT_SetActivityType (BTA_SAVEREPORT);
#endif // USE_OWN_ERROR_MESSAGE_WINDOW

    BT_SetDialogMessage(
        BTDM_INTRO2,
        "\
                                                This is X-Ray Engine v1.6 crash reporting client. \
                                                                                                                                                                        To help the development process, \
                                                                                                                                                                                                                                                                                                                                                                                                                                                                please Submit Bug or save report and email it manually (button More...).\
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                \r\nMany thanks in advance and sorry for the inconvenience."
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                );

    BT_SetPreErrHandler(PreErrorHandler, 0);
    BT_SetAppName("XRay Engine");
    BT_SetReportFormat(BTRF_TEXT);
    BT_SetFlags(/**/BTF_DETAILEDMODE | /**BTF_EDIETMAIL | /**/BTF_ATTACHREPORT /**| BTF_LISTPROCESSES /**| BTF_SHOWADVANCEDUI /**| BTF_SCREENCAPTURE/**/);

    u32 const minidump_flags =
#ifndef MASTER_GOLD
        (
        MiniDumpWithDataSegs |
        // MiniDumpWithFullMemory |
// MiniDumpWithHandleData |
// MiniDumpFilterMemory |
// MiniDumpScanMemory |
// MiniDumpWithUnloadedModules |
# ifndef _EDITOR
        MiniDumpWithIndirectlyReferencedMemory |
# endif // _EDITOR
// MiniDumpFilterModulePaths |
// MiniDumpWithProcessThreadData |
// MiniDumpWithPrivateReadWriteMemory |
// MiniDumpWithoutOptionalData |
// MiniDumpWithFullMemoryInfo |
// MiniDumpWithThreadInfo |
        // MiniDumpWithCodeSegs |
        0
        );
#else // #ifndef MASTER_GOLD
        dedicated ?
    MiniDumpNoDump :
                   (
                   MiniDumpWithDataSegs |
                   // MiniDumpWithFullMemory |
// MiniDumpWithHandleData |
// MiniDumpFilterMemory |
// MiniDumpScanMemory |
// MiniDumpWithUnloadedModules |
# ifndef _EDITOR
                   MiniDumpWithIndirectlyReferencedMemory |
# endif // _EDITOR
// MiniDumpFilterModulePaths |
// MiniDumpWithProcessThreadData |
// MiniDumpWithPrivateReadWriteMemory |
// MiniDumpWithoutOptionalData |
// MiniDumpWithFullMemoryInfo |
// MiniDumpWithThreadInfo |
                   // MiniDumpWithCodeSegs |
                   0
                   );
#endif // #ifndef MASTER_GOLD

    BT_SetDumpType(minidump_flags);
    BT_SetSupportEMail("cop-crash-report@stalker-game.com");
    // BT_SetSupportServer ("localhost", 9999);
    // BT_SetSupportURL ("www.gsc-game.com");
}
#endif //-USE_BUG_TRAP

//extern void BuildStackTrace(struct _EXCEPTION_POINTERS* pExceptionInfo);
typedef LONG WINAPI UnhandledExceptionFilterType(struct _EXCEPTION_POINTERS* pExceptionInfo);
typedef LONG (__stdcall* PFNCHFILTFN)(EXCEPTION_POINTERS* pExPtrs);
extern "C" BOOL __stdcall SetCrashHandlerFilter(PFNCHFILTFN pFn);

static UnhandledExceptionFilterType* previous_filter = 0;

#ifdef USE_OWN_MINI_DUMP
typedef BOOL (WINAPI* MINIDUMPWRITEDUMP)(HANDLE hProcess, DWORD dwPid, HANDLE hFile, MINIDUMP_TYPE DumpType,
    CONST PMINIDUMP_EXCEPTION_INFORMATION ExceptionParam,
    CONST PMINIDUMP_USER_STREAM_INFORMATION UserStreamParam,
    CONST PMINIDUMP_CALLBACK_INFORMATION CallbackParam
    );

void save_mini_dump (_EXCEPTION_POINTERS* pExceptionInfo)
{
    // firstly see if dbghelp.dll is around and has the function we need
// look next to the EXE first, as the one in System32 might be old
    // (e.g. Windows 2000)
    HMODULE hDll = NULL;
    string_path szDbgHelpPath;

    if (GetModuleFileName( NULL, szDbgHelpPath, _MAX_PATH ))
    {
        char* pSlash = strchr( szDbgHelpPath, '\\' );
        if (pSlash)
        {
            xr_strcpy (pSlash+1, sizeof(szDbgHelpPath)-(pSlash - szDbgHelpPath), "DBGHELP.DLL" );
            hDll = ::LoadLibrary( szDbgHelpPath );
        }
    }

    if (hDll==NULL)
    {
        // load any version we can
        hDll = ::LoadLibrary( "DBGHELP.DLL" );
    }

    LPCTSTR szResult = NULL;

    if (hDll)
    {
        MINIDUMPWRITEDUMP pDump = (MINIDUMPWRITEDUMP)::GetProcAddress( hDll, "MiniDumpWriteDump" );
        if (pDump)
        {
            string_path szDumpPath;
            string_path szScratch;
            string64 t_stemp;

            timestamp (t_stemp);
            xr_strcpy ( szDumpPath, Core.ApplicationName);
            xr_strcat ( szDumpPath, "_" );
            xr_strcat ( szDumpPath, Core.UserName );
            xr_strcat ( szDumpPath, "_" );
            xr_strcat ( szDumpPath, t_stemp );
            xr_strcat ( szDumpPath, ".mdmp" );

            // Anomaly Coop: after the core's teardown there is no FS: the dump goes next to the log (its path stays), not
            // into the game's working folder, where nobody looked for it
            const string_path& log_path = xrLogger::GetLogPath();
            LPCSTR log_slash = strrchr(log_path, '\\');
            if (!xr_FS && log_slash)
            {
                string_path temp;
                xr_strcpy (temp,szDumpPath);
                xr_strcpy (szDumpPath,log_path);
                szDumpPath[log_slash - log_path + 1] = 0;
                xr_strcat (szDumpPath,temp);
            }
            else
            __try
            {
                if (FS.path_exist("$logs$"))
                    FS.update_path (szDumpPath,"$logs$",szDumpPath);
            }
            __except( EXCEPTION_EXECUTE_HANDLER )
            {
                string_path temp;
                xr_strcpy (temp,szDumpPath);
                xr_strcpy (szDumpPath,"logs/");
                xr_strcat (szDumpPath,temp);
            }

            // create the file
            HANDLE hFile = ::CreateFile( szDumpPath, GENERIC_WRITE, FILE_SHARE_WRITE, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL );
            if (INVALID_HANDLE_VALUE==hFile)
            {
                // try to place into current directory
                MoveMemory (szDumpPath,szDumpPath+5,strlen(szDumpPath));
                hFile = ::CreateFile( szDumpPath, GENERIC_WRITE, FILE_SHARE_WRITE, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL );
            }
            if (hFile!=INVALID_HANDLE_VALUE)
            {
                _MINIDUMP_EXCEPTION_INFORMATION ExInfo;

                ExInfo.ThreadId = ::GetCurrentThreadId();
                ExInfo.ExceptionPointers = pExceptionInfo;
                ExInfo.ClientPointers = NULL;

                // write the dump
                MINIDUMP_TYPE dump_flags = MINIDUMP_TYPE(MiniDumpNormal | MiniDumpFilterMemory | MiniDumpScanMemory );

                BOOL bOK = pDump( GetCurrentProcess(), GetCurrentProcessId(), hFile, dump_flags, &ExInfo, NULL, NULL );
                if (bOK)
                {
                    xr_sprintf( szScratch, "Saved dump file to '%s'", szDumpPath );
                    szResult = szScratch;
                    // retval = EXCEPTION_EXECUTE_HANDLER;
                }
                else
                {
                    xr_sprintf( szScratch, "Failed to save dump file to '%s' (error %d)", szDumpPath, GetLastError() );
                    szResult = szScratch;
                }
                ::CloseHandle(hFile);
            }
            else
            {
                xr_sprintf( szScratch, "Failed to create dump file '%s' (error %d)", szDumpPath, GetLastError() );
                szResult = szScratch;
            }
        }
        else
        {
            szResult = "DBGHELP.DLL too old";
        }
    }
    else
    {
        szResult = "DBGHELP.DLL not found";
    }
}
#endif //-USE_OWN_MINI_DUMP

void format_message(LPSTR buffer, const u32& buffer_size)
{
	LPVOID message;
	DWORD error_code = GetLastError();

	if (!error_code)
	{
		*buffer = 0;
		return;
	}

	FormatMessage(
		FORMAT_MESSAGE_ALLOCATE_BUFFER |
		FORMAT_MESSAGE_FROM_SYSTEM,
		NULL,
		error_code,
		MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
		(LPSTR)&message,
		0,
		NULL
	);

	xr_sprintf(buffer, buffer_size, "[error][%8d] : %s", error_code, message);
	LocalFree(message);
}

#ifndef _EDITOR
#include <errorrep.h>
#pragma comment( lib, "faultrep.lib" )
#endif //-!_EDITOR

#ifdef NO_BUG_TRAP
// Anomaly Coop: the first lines of a crash: the exception's code and place (module+offset, the
// players have no PDB), what an access violation touched, and the memory of that moment (the machines of the reports are
// often at their commit limit). Fixed buffers, no Lua, no lock of ours; Msg itself (immediate mode) copies the line into a
// string and takes the logger's critical sections, as every other line of this handler does.
static void log_crash_header(const _EXCEPTION_POINTERS* pExceptionInfo)
{
	const EXCEPTION_RECORD* record = pExceptionInfo ? pExceptionInfo->ExceptionRecord : nullptr;
	if (record)
	{
		char where[MAX_PATH + 32];
		describe_code_address(record->ExceptionAddress, where, sizeof(where));
		Msg("! crash: exception 0x%08X at %s", static_cast<unsigned>(record->ExceptionCode), where);
		if ((record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION || record->ExceptionCode == EXCEPTION_IN_PAGE_ERROR) &&
			record->NumberParameters >= 2)
		{
			const ULONG_PTR kind = record->ExceptionInformation[0];
			LPCSTR operation = kind == 0 ? "read" : (kind == 1 ? "write" : (kind == 8 ? "execute (DEP)" : "access"));
			Msg("! crash: access violation: %s of the address 0x%p", operation,
				reinterpret_cast<const void*>(record->ExceptionInformation[1]));
		}
	}

	MEMORYSTATUSEX memory;
	memory.dwLength = sizeof(memory);
	if (GlobalMemoryStatusEx(&memory))
	{
		const unsigned long long mb = 1024ull * 1024ull;
		Msg("! crash: system memory: commit %llu of %llu MB used, physical %llu of %llu MB free, load %u%%",
			(memory.ullTotalPageFile - memory.ullAvailPageFile) / mb, memory.ullTotalPageFile / mb, memory.ullAvailPhys / mb,
			memory.ullTotalPhys / mb, static_cast<unsigned>(memory.dwMemoryLoad));
	}

	PROCESS_MEMORY_COUNTERS_EX counters;
	ZeroMemory(&counters, sizeof(counters));
	counters.cb = sizeof(counters);
	if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof(counters)))
	{
		const unsigned long long mb = 1024ull * 1024ull;
		Msg("! crash: process memory: private %llu MB (peak %llu MB), working set %llu MB (peak %llu MB)",
			static_cast<unsigned long long>(counters.PrivateUsage) / mb,
			static_cast<unsigned long long>(counters.PeakPagefileUsage) / mb,
			static_cast<unsigned long long>(counters.WorkingSetSize) / mb,
			static_cast<unsigned long long>(counters.PeakWorkingSetSize) / mb);
	}
}

//AVO: simplify function
LONG WINAPI UnhandledFilter(_EXCEPTION_POINTERS* pExceptionInfo)
{
	silent_fatal_begin();
    xrLogger::SetImmediateMode(true);
	string256 error_message;
	format_message(error_message, sizeof(error_message));
	log_crash_header(pExceptionInfo); // Anomaly Coop: after format_message (it reads GetLastError), before anything else

	CONTEXT save = *pExceptionInfo->ContextRecord;
	//    BuildStackTrace(pExceptionInfo);
	*pExceptionInfo->ContextRecord = save;

    if (Debug.get_crashhandler())
        Debug.get_crashhandler()();

	if (shared_str_initialized)
		Msg("stack trace:\n");

    LogStackTrace(nullptr, true);

	if (!IsDebuggerPresent() && !Debug.silent_fatal()) // Anomaly Coop: the player's clipboard
	{
		os_clipboard::copy_to_clipboard("stack trace:\r\n\r\n");
	}

	//    string4096 buffer;
	//    for (int i = 0; i < g_stackTraceCount; ++i)
	//    {
	//        if (shared_str_initialized)
	//            Msg("%s", g_stackTrace[i]);
	//        xr_sprintf(buffer, sizeof(buffer), "%s\r\n", g_stackTrace[i]);
	//#ifdef DEBUG
	//        if (!IsDebuggerPresent())
	//            os_clipboard::update_clipboard(buffer);
	//#endif //-DEBUG
	//    }

	if (*error_message)
	{
		if (shared_str_initialized)
			Msg("\n%s", error_message);

		xr_strcat(error_message, sizeof(error_message), "\r\n");
#ifdef DEBUG
        if (!IsDebuggerPresent())
            os_clipboard::update_clipboard(buffer);
#endif //-DEBUG
	}

	if (pExceptionInfo->ExceptionRecord)
	{
		Msg("at address 0x%p", pExceptionInfo->ExceptionRecord->ExceptionAddress);
	}
	//return EXCEPTION_CONTINUE_EXECUTION;

    xrLogger::FlushLog();

	string_path report = "";
	if (shared_str_initialized)
	{
		string4096 what;
		const EXCEPTION_RECORD* er = pExceptionInfo->ExceptionRecord;
		if (er && er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2)
			xr_sprintf(what, "Unhandled exception 0x%08X (access violation %s 0x%p) at 0x%p\n%s", er->ExceptionCode,
			           er->ExceptionInformation[0] == 1 ? "writing" : (er->ExceptionInformation[0] == 8 ? "executing" : "reading"),
			           (void*)er->ExceptionInformation[1], er->ExceptionAddress, error_message);
		else
			xr_sprintf(what, "Unhandled exception 0x%08X at 0x%p\n%s", er ? er->ExceptionCode : 0,
			           er ? er->ExceptionAddress : nullptr, error_message);
		// Inside a fatal error's reporting: that error is the cause
		if (s_fatal_in_progress && s_fatal_in_progress[0])
		{
			string4096 exception;
			xr_strcpy(exception, what);
			xr_sprintf(what, "%s\nthen, while it was being reported: %s", s_fatal_in_progress, exception);
		}
		xr_strcpy(report, crash_report::write(what, pExceptionInfo->ContextRecord));
	}

# ifdef USE_OWN_MINI_DUMP
	save_mini_dump(pExceptionInfo);
# endif // USE_OWN_MINI_DUMP

    if (IsDebuggerPresent())
        DebugBreak();

	if (no_dialog())
		TerminateProcess(GetCurrentProcess(), 1); // Anomaly Coop: not back to the system either, the search ends in its dialog

	ShowCursor(true);
	ShowWindow(GetActiveWindow(), SW_FORCEMINIMIZE);
	string1024 box;
	xr_sprintf(box, "Unhandled exception occured. See log for details%s%s", report[0] ? "\n\nCrash report: " : "", report);
	MessageBox(
		GetTopWindow(NULL),
		box,
		"Fatal Error",
		MB_OK | MB_ICONERROR | MB_SYSTEMMODAL
	);
	//    TerminateProcess(GetCurrentProcess(), 1);

	return (EXCEPTION_CONTINUE_SEARCH);
}

//-AVO
#else
LONG WINAPI UnhandledFilter(_EXCEPTION_POINTERS* pExceptionInfo)
{
    string256 error_message;
    format_message(error_message, sizeof(error_message));

    if (!error_after_dialog && !strstr(GetCommandLine(), "-no_call_stack_assert"))
    {
        CONTEXT save = *pExceptionInfo->ContextRecord;
        BuildStackTrace(pExceptionInfo);
        *pExceptionInfo->ContextRecord = save;

        if (shared_str_initialized)
            Msg("stack trace:\n");

        if (!IsDebuggerPresent())
        {
            os_clipboard::copy_to_clipboard("stack trace:\r\n\r\n");
        }

        string4096 buffer;
        for (int i = 0; i < g_stackTraceCount; ++i)
        {
            if (shared_str_initialized)
                Msg("%s", g_stackTrace[i]);
            xr_sprintf(buffer, sizeof(buffer), "%s\r\n", g_stackTrace[i]);
#ifdef DEBUG
            if (!IsDebuggerPresent())
                os_clipboard::update_clipboard(buffer);
#endif //-DEBUG
        }

        if (*error_message)
        {
            if (shared_str_initialized)
                Msg("\n%s", error_message);

            xr_strcat(error_message, sizeof(error_message), "\r\n");
#ifdef DEBUG
            if (!IsDebuggerPresent())
                os_clipboard::update_clipboard(buffer);
#endif //-DEBUG
        }
    }

    if (shared_str_initialized)
        FlushLog();

#ifndef USE_OWN_ERROR_MESSAGE_WINDOW
# ifdef USE_OWN_MINI_DUMP
    save_mini_dump (pExceptionInfo);
# endif // USE_OWN_MINI_DUMP
#else // USE_OWN_ERROR_MESSAGE_WINDOW
    if (!error_after_dialog)
    {
        if (Debug.get_on_dialog())
            Debug.get_on_dialog() (true);
        MessageBox(
            NULL,
            "Fatal error occured\n\nPress OK to abort program execution",
            "Fatal Error",
            MB_OK | MB_ICONERROR | MB_SYSTEMMODAL
            );
    }

#endif // USE_OWN_ERROR_MESSAGE_WINDOW

#ifndef _EDITOR
    ReportFault(pExceptionInfo, 0);
#endif

    if (!previous_filter)
    {
#ifdef USE_OWN_ERROR_MESSAGE_WINDOW
        if (Debug.get_on_dialog())
            Debug.get_on_dialog() (false);
#endif // USE_OWN_ERROR_MESSAGE_WINDOW

        return (EXCEPTION_CONTINUE_SEARCH);
    }

    previous_filter(pExceptionInfo);

#ifdef USE_OWN_ERROR_MESSAGE_WINDOW
    if (Debug.get_on_dialog())
        Debug.get_on_dialog() (false);
#endif // USE_OWN_ERROR_MESSAGE_WINDOW
    return (EXCEPTION_CONTINUE_SEARCH);
}
#endif //-NO_BUG_TRAP

//////////////////////////////////////////////////////////////////////
#ifdef M_BORLAND
namespace std
{
    extern new_handler _RTLENTRY _EXPFUNC set_new_handler(new_handler new_p);
};

static void __cdecl def_new_handler()
{
    FATAL ("Out of memory.");
}

void xrDebug::_initialize (const bool& dedicated)
{
    handler = 0;
    m_on_dialog = 0;
    std::set_new_handler (def_new_handler); // exception-handler for 'out of memory' condition
    // ::SetUnhandledExceptionFilter (UnhandledFilter); // exception handler to all "unhandled" exceptions
}
#else
typedef int (__cdecl* _PNH)(size_t);
_CRTIMP int __cdecl _set_new_mode(int);
//_CRTIMP _PNH __cdecl _set_new_handler(_PNH);

#ifdef LEGACY_CODE
#ifndef USE_BUG_TRAP
void _terminate()
{
    if (strstr(GetCommandLine(),"-silent_error_mode"))
        exit (-1);

    string4096 assertion_info;

    Debug.gather_info (
        nullptr,
        "Unexpected application termination",
        0,
        0,
#ifdef ANONYMOUS_BUILD
        "",
        0,
#else
        __FILE__,
        __LINE__,
#endif
#ifndef _EDITOR
        __FUNCTION__,
#else // _EDITOR
        "",
#endif // _EDITOR
        assertion_info
        );

    LPCSTR endline = "\r\n";
    LPSTR buffer = assertion_info + xr_strlen(assertion_info);
    buffer += xr_sprintf(buffer, sizeof(buffer), "Press OK to abort execution%s",endline);

    MessageBox (
        GetTopWindow(NULL),
        assertion_info,
        "Fatal Error",
        MB_OK|MB_ICONERROR|MB_SYSTEMMODAL
        );

    exit (-1);
    // FATAL ("Unexpected application termination");
}
#endif //-!USE_BUG_TRAP
#endif //-LEGACY_CODE

static void handler_base(LPCSTR reason_string)
{
	bool ignore_always = false;
	Debug.backend(
		nullptr,
		reason_string,
		0,
		0,
		DEBUG_INFO,
		ignore_always
	);
}

static void invalid_parameter_handler(
	const wchar_t* expression,
	const wchar_t* function,
	const wchar_t* file,
	unsigned int line,
	uintptr_t reserved
)
{
	bool ignore_always = false;

	string4096 expression_;
	string4096 function_;
	string4096 file_;
	size_t converted_chars = 0;
	// errno_t err =
	if (expression)
		wcstombs_s(
			&converted_chars,
			expression_,
			sizeof(expression_),
			expression,
			(wcslen(expression) + 1) * 2 * sizeof(char)
		);
	else
		xr_strcpy(expression_, "");

	if (function)
		wcstombs_s(
			&converted_chars,
			function_,
			sizeof(function_),
			function,
			(wcslen(function) + 1) * 2 * sizeof(char)
		);
	else
		xr_strcpy(function_, __FUNCTION__);

	if (file)
		wcstombs_s(
			&converted_chars,
			file_,
			sizeof(file_),
			file,
			(wcslen(file) + 1) * 2 * sizeof(char)
		);
	else
	{
		line = __LINE__;
		xr_strcpy(file_, __FILE__);
	}

	Debug.backend(
		expression_,
		"invalid parameter",
		0,
		0,
		file_,
		line,
		function_,
		ignore_always
	);
}

static void pure_call_handler()
{
	handler_base("pure virtual function call");
}

#ifdef XRAY_USE_EXCEPTIONS
static void unexpected_handler()
{
    handler_base("unexpected program termination");
}
#endif // XRAY_USE_EXCEPTIONS

static void abort_handler(int signal)
{
	handler_base("application is aborting");
}

static void floating_point_handler(int signal)
{
	handler_base("floating point error");
}

static void illegal_instruction_handler(int signal)
{
	handler_base("illegal instruction");
}

// static void storage_access_handler (int signal)
// {
// handler_base ("illegal storage access");
// }

static void termination_handler(int signal)
{
	handler_base("termination with exit code 3");
}

void debug_on_thread_spawn()
{
#ifdef USE_BUG_TRAP
    BT_SetTerminate();
#else // USE_BUG_TRAP
	//std::set_terminate (_terminate);
#endif // USE_BUG_TRAP

	_set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
	signal(SIGABRT, abort_handler);
	signal(SIGABRT_COMPAT, abort_handler);
	signal(SIGFPE, floating_point_handler);
	signal(SIGILL, illegal_instruction_handler);
	signal(SIGINT, 0);
	// signal (SIGSEGV, storage_access_handler);
	signal(SIGTERM, termination_handler);

	_set_invalid_parameter_handler(&invalid_parameter_handler);

	_set_new_mode(1);
	_set_new_handler(&out_of_memory_handler);
	// std::set_new_handler (&std_out_of_memory_handler);

	_set_purecall_handler(&pure_call_handler);

#if 0// should be if we use exceptions
    std::set_unexpected(_terminate);
#endif
}

void xrDebug::_initialize(const bool& dedicated)
{
	static bool is_dedicated = dedicated;

	*g_bug_report_file = 0;

	debug_on_thread_spawn();

#ifdef USE_BUG_TRAP
    SetupExceptionHandler(is_dedicated);
#endif // USE_BUG_TRAP
	previous_filter = ::SetUnhandledExceptionFilter(UnhandledFilter); // exception handler to all "unhandled" exceptions
	// Anomaly Coop: a fault that never reaches the filter (a corrupted heap, a fast fail) leaves no system dialog for the launcher to wait on
	if (no_dialog())
		SetErrorMode(SetErrorMode(0) | SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);

#if 0
    struct foo
    {
        static void recurs(const u32& count)
        {
            if (!count)
                return;

            _alloca (4096);
            recurs (count - 1);
        }
    };
    foo::recurs (u32(-1));
    std::terminate ();
#endif // 0
}
#endif
