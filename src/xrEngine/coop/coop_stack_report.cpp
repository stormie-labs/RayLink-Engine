#include "stdafx.h"
#include "coop_stack_report.h"

#include "../../xrCoop/coop_stack_report_rules.h"
#include "../../xrCore/dbghelp_walk_lock.h"

#include <dbghelp.h> // the types only: the functions are bound from the system's dbghelp.dll at run time

#include <atomic>
#include <cstdio>
#include <cstring>

namespace coop_stack_report
{
namespace
{
using namespace coop::stack_report;

constexpr u32 kSymbolName = 512;
// The longest a report waits for DbgHelp held by another thread (the log's own walk), as that walk waits for its turn: a crash
// or a hang may come while the holder waits for the crashing thread.
constexpr std::chrono::milliseconds kWalkWait{2000};

// DbgHelp from the system folder (or the copy already loaded), bound once at install; a null member: not there.
struct DbgHelp
{
	decltype(&::SymInitialize) init = nullptr;
	decltype(&::SymCleanup) cleanup = nullptr;
	decltype(&::SymGetOptions) get_options = nullptr;
	decltype(&::SymSetOptions) set_options = nullptr;
	decltype(&::StackWalk64) walk = nullptr;
	decltype(&::SymFunctionTableAccess64) table = nullptr;
	decltype(&::SymGetModuleBase64) module_base = nullptr;
	decltype(&::SymFromAddr) from_addr = nullptr;
	decltype(&::SymGetLineFromAddr64) line = nullptr;
	decltype(&::MiniDumpWriteDump) dump = nullptr;

	DbgHelp()
	{
		HMODULE dll = GetModuleHandleW(L"dbghelp.dll");
		if (!dll)
			dll = LoadLibraryExW(L"dbghelp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
		if (!dll)
			return;
		bind(dll, init, "SymInitialize");
		bind(dll, cleanup, "SymCleanup");
		bind(dll, get_options, "SymGetOptions");
		bind(dll, set_options, "SymSetOptions");
		bind(dll, walk, "StackWalk64");
		bind(dll, table, "SymFunctionTableAccess64");
		bind(dll, module_base, "SymGetModuleBase64");
		bind(dll, from_addr, "SymFromAddr");
		bind(dll, line, "SymGetLineFromAddr64");
		bind(dll, dump, "MiniDumpWriteDump");
	}

	template<class F>
	static void bind(HMODULE dll, F& f, const char* name)
	{
		f = reinterpret_cast<F>(GetProcAddress(dll, name));
	}

	bool can_walk() const { return init && cleanup && get_options && set_options && walk && table && module_base; }
};

const DbgHelp& dbghelp()
{
	static const DbgHelp d;
	return d;
}

std::atomic<bool> g_crashed{false};
std::atomic<crashhandler*> g_next_hook{nullptr};

// What the loaded image at an address says of itself: its base, file, size and link time.
struct Module
{
	u64 base = 0;
	char path[MAX_PATH] = {};
	u32 size = 0;
	u32 stamp = 0;
};

bool module_of(u64 address, Module& out)
{
	HMODULE h = nullptr;
	if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
	        reinterpret_cast<LPCSTR>(address), &h) || !h)
		return false;
	out.base = u64(h);
	if (!GetModuleFileNameA(h, out.path, MAX_PATH))
		out.path[0] = '\0';
	const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(h);
	if (dos->e_magic == IMAGE_DOS_SIGNATURE)
	{
		const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(reinterpret_cast<const BYTE*>(h) + dos->e_lfanew);
		if (nt->Signature == IMAGE_NT_SIGNATURE)
		{
			out.size = nt->OptionalHeader.SizeOfImage;
			out.stamp = nt->FileHeader.TimeDateStamp;
		}
	}
	return true;
}

// The return addresses of the stack from `context`; without DbgHelp only the address the context stands at.
u32 walk(HANDLE thread, CONTEXT context, bool symbols, u64 (&frames)[kMaxFrames])
{
	STACKFRAME64 frame = {};
#if defined(_M_X64)
	const DWORD machine = IMAGE_FILE_MACHINE_AMD64;
	frame.AddrPC.Offset = context.Rip;
	frame.AddrStack.Offset = context.Rsp;
	frame.AddrFrame.Offset = context.Rbp;
#else
	const DWORD machine = IMAGE_FILE_MACHINE_I386;
	frame.AddrPC.Offset = context.Eip;
	frame.AddrStack.Offset = context.Esp;
	frame.AddrFrame.Offset = context.Ebp;
#endif
	frame.AddrPC.Mode = frame.AddrStack.Mode = frame.AddrFrame.Mode = AddrModeFlat;
	if (!symbols)
	{
		frames[0] = frame.AddrPC.Offset;
		return frames[0] ? 1 : 0;
	}
	const DbgHelp& d = dbghelp();
	u32 count = 0;
	while (count < kMaxFrames &&
	       d.walk(machine, GetCurrentProcess(), thread, &frame, &context, nullptr, d.table, d.module_base, nullptr))
	{
		if (!frame.AddrPC.Offset)
			break;
		frames[count++] = frame.AddrPC.Offset;
	}
	return count;
}

// A file written line by line with WriteFile: no CRT stream, as the crash path may hold the CRT's locks.
class Out
{
public:
	explicit Out(const char* path)
		: m_file(CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr))
	{
	}
	~Out()
	{
		if (ok())
			CloseHandle(m_file);
	}
	Out(const Out&) = delete;
	Out& operator=(const Out&) = delete;

	bool ok() const { return m_file != INVALID_HANDLE_VALUE; }

	void line(const char* text)
	{
		DWORD written = 0;
		WriteFile(m_file, text, DWORD(std::strlen(text)), &written, nullptr);
		WriteFile(m_file, "\r\n", 2, &written, nullptr);
	}

private:
	HANDLE m_file;
};

// The function and source line of an address; empty strings when the symbols say nothing.
void describe(u64 address, Frame& f, char (&symbol)[kSymbolName], char (&file)[MAX_PATH])
{
	symbol[0] = file[0] = '\0';
	const DbgHelp& d = dbghelp();
	alignas(SYMBOL_INFO) char storage[sizeof(SYMBOL_INFO) + kSymbolName];
	auto* info = reinterpret_cast<SYMBOL_INFO*>(storage);
	std::memset(storage, 0, sizeof(storage));
	info->SizeOfStruct = sizeof(SYMBOL_INFO);
	info->MaxNameLen = kSymbolName - 1;
	DWORD64 displacement = 0;
	if (d.from_addr && d.from_addr(GetCurrentProcess(), address, &displacement, info))
	{
		std::snprintf(symbol, sizeof(symbol), "%s", info->Name);
		f.symbol = symbol;
		f.displacement = displacement;
	}
	IMAGEHLP_LINE64 line = {};
	line.SizeOfStruct = sizeof(line);
	DWORD column = 0;
	if (d.line && d.line(GetCurrentProcess(), address, &column, &line) && line.FileName)
	{
		std::snprintf(file, sizeof(file), "%s", line.FileName);
		f.file = file;
		f.line = line.LineNumber;
	}
}

void on_crash()
{
	if (!g_crashed.exchange(true))
	{
		CONTEXT context = {};
		RtlCaptureContext(&context);
		char path[MAX_PATH];
		if (path_next_to_log(path, sizeof(path), "crash", "stack.txt") &&
		    write(path, "crash: the stack of the thread that crashed, the crash handler's own frames first",
		        GetCurrentThread(), context))
			Msg("* stack report: %s", file_name_of(path));
	}
	if (const auto next = g_next_hook.load())
		next();
}
} // namespace

// Once per process and never taken out: a hook installed after ours may keep ours as its next, so a second link of ours
// would make the chain a loop.
void install_crash_hook()
{
	static bool linked = false;
	dbghelp(); // bound now, not inside a crash
	if (linked)
		return;
	linked = true;
	g_next_hook = Debug.get_crashhandler();
	Debug.set_crashhandler(&on_crash);
}

bool crashed()
{
	return g_crashed.load();
}

bool path_next_to_log(char* out, size_t size, const char* what, const char* ext)
{
	const char* log = xrLogger::GetLogPath();
	const size_t folder = size_t(file_name_of(log) - log);
	if (!folder)
		return false;
	char program[MAX_PATH];
	if (!GetModuleFileNameA(nullptr, program, MAX_PATH))
		program[0] = '\0';
	char* name = const_cast<char*>(file_name_of(program));
	if (char* dot = std::strrchr(name, '.'))
		*dot = '\0';
	SYSTEMTIME t;
	GetLocalTime(&t);
	char file[MAX_PATH];
	file_name(file, sizeof(file), name, what, ext, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
	const int n = std::snprintf(out, size, "%.*s%s", int(folder), log, file);
	return n > 0 && size_t(n) < size;
}

bool write(const char* path, const char* reason, HANDLE thread, const CONTEXT& context)
{
	Out out(path);
	if (!out.ok())
		return false;
	const DbgHelp& d = dbghelp();
	char line[kLineSize];
	char program[MAX_PATH];
	if (!GetModuleFileNameA(nullptr, program, MAX_PATH))
		program[0] = '\0';
	out.line(reason);
	std::snprintf(line, sizeof(line), "program %s, process %lu, thread %lu", file_name_of(program), GetCurrentProcessId(),
		GetThreadId(thread));
	out.line(line);

	// The search path is the program's folder: a .pdb lies beside its module or nowhere, no symbol server is asked. DbgHelp only
	// on its turn (dbghelp_walk_lock): after kWalkWait without it, the address the thread stood at, read without DbgHelp.
	std::unique_lock<std::recursive_timed_mutex> turn(dbghelp_walk_lock(), std::defer_lock);
	if (d.can_walk() && turn.try_lock_for(kWalkWait))
	{
		char folder[MAX_PATH];
		std::snprintf(folder, sizeof(folder), "%.*s", int(file_name_of(program) - program), program);
		const DWORD options = d.get_options();
		d.set_options(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES | SYMOPT_FAIL_CRITICAL_ERRORS |
			SYMOPT_NO_PROMPTS);
		// FALSE when another walker holds the process: its session serves this one too, and it cleans up after itself
		const bool own = d.init(GetCurrentProcess(), folder, TRUE) != FALSE;
		u64 frames[kMaxFrames];
		const u32 count = walk(thread, context, true, frames);
		ModuleSet modules;
		out.line(count ? "frames:" : "frames: none could be walked");
		for (u32 i = 0; i < count; ++i)
		{
			// a return address points after its call: the call's own line is one byte back
			const u64 at = i ? frames[i] - 1 : frames[i];
			Frame f;
			f.address = frames[i];
			Module m;
			if (module_of(at, m))
			{
				f.module = m.path;
				f.module_base = m.base;
				modules.add(m.base);
			}
			char symbol[kSymbolName];
			char file[MAX_PATH];
			describe(at, f, symbol, file);
			format_frame(line, sizeof(line), i, f);
			out.line(line);
		}
		out.line("modules:");
		for (u32 i = 0; i < modules.count(); ++i)
		{
			Module m;
			if (!module_of(modules.base(i), m))
				continue;
			std::snprintf(line, sizeof(line), "%s base 0x%llx size 0x%x stamp 0x%08x", file_name_of(m.path),
				static_cast<unsigned long long>(m.base), m.size, m.stamp);
			out.line(line);
		}
		if (own)
			d.cleanup(GetCurrentProcess());
		d.set_options(options);
		return true;
	}

	if (d.can_walk())
		out.line("frames: DbgHelp stayed busy on another thread, only the address the thread stood at");
	else
		out.line("frames: DbgHelp is unavailable, only the address the thread stood at");
	u64 frames[kMaxFrames];
	if (walk(thread, context, false, frames))
	{
		Frame f;
		f.address = frames[0];
		Module m;
		if (module_of(frames[0], m))
		{
			f.module = m.path;
			f.module_base = m.base;
		}
		format_frame(line, sizeof(line), 0, f);
		out.line(line);
	}
	return true;
}

bool write_minidump(const char* path)
{
	const DbgHelp& d = dbghelp();
	if (!d.dump)
		return false;
	const HANDLE file = CreateFileA(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE)
		return false;
	// On DbgHelp's turn when it comes within kWalkWait; without it after that (a hang inside a walk holds it for good): the dump
	// stops every other thread of the process while it writes, the holder too.
	std::unique_lock<std::recursive_timed_mutex> turn(dbghelp_walk_lock(), std::defer_lock);
	static_cast<void>(turn.try_lock_for(kWalkWait)); // the dump goes on either way
	// The stock crash dump's kind (xrDebugNew.cpp save_mini_dump): the stacks of all threads and the memory they point to.
	const auto kind = MINIDUMP_TYPE(MiniDumpNormal | MiniDumpFilterMemory | MiniDumpScanMemory);
	const BOOL ok = d.dump(GetCurrentProcess(), GetCurrentProcessId(), file, kind, nullptr, nullptr, nullptr);
	CloseHandle(file);
	if (!ok)
		DeleteFileA(path);
	return ok != FALSE;
}
} // namespace coop_stack_report
