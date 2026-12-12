#include "stdafx.h"
#include "coop_hang_watchdog.h"

#include "coop_stack_report.h"
#include "../XR_IOConsole.h"
#include "../xr_ioc_cmd.h"
#include "../../xrCoop/coop_stack_report_rules.h"

#include <cstring>
#include <thread>

namespace coop_hang_watchdog
{
namespace
{
using namespace coop::device;

constexpr DWORD kLookMs = 1000; // one look a second
constexpr DWORD kEvidenceWaitMs = 30000; // the dump and the report; then the process closes without them
constexpr DWORD kLogWaitMs = 5000; // the log line: the hung thread may hold the log
constexpr UINT kExitCode = 0x48414E47; // "HANG": the launcher and the stands tell a closed hang from a crash

int g_limit_s = int(kHangDefaultSec); // hang_watchdog_sec
BlockingMark g_blocking; // the last blocking work the game announced (blocking_work)

// The main thread shows a dialog box (a message box, an error): its own loop runs, not the game's.
BOOL CALLBACK find_dialog(HWND window, LPARAM found)
{
	char name[16];
	if (IsWindowVisible(window) && GetClassNameA(window, name, sizeof(name)) && !std::strcmp(name, "#32770"))
	{
		*reinterpret_cast<bool*>(found) = true;
		return FALSE;
	}
	return TRUE;
}

// What the closing step hands to its helper threads; it lives on the watcher's stack until the process ends.
struct Evidence
{
	HANDLE main;
	CONTEXT context;
	bool have_context;
	u32 counted_ms;
	u32 limit_s;
	char dump[MAX_PATH];
	bool dumped;
};

DWORD WINAPI collect(LPVOID data)
{
	Evidence& e = *static_cast<Evidence*>(data);
	char report[MAX_PATH];
	if (e.have_context && coop::stack_report::report_path_of(e.dump, report, sizeof(report)))
	{
		char reason[160];
		xr_sprintf(reason, "hang: the main thread has not finished a frame for %u s (hang_watchdog_sec %u)", e.counted_ms / 1000,
			e.limit_s);
		coop_stack_report::write(report, reason, e.main, e.context);
	}
	e.dumped = coop_stack_report::write_minidump(e.dump);
	return 0;
}

// The hang's line, on disk before the dump: a dump of its own process stops every other thread of it while it writes, the log's
// writer and the watcher too, so nothing can bound a dump that never ends. The log goes immediate first, so this line and the
// dump's after it are written by the helper itself and not left in the writer's queue when the process is terminated.
DWORD WINAPI tell(LPVOID data)
{
	const Evidence& e = *static_cast<const Evidence*>(data);
	xrLogger::SetImmediateMode(true);
	Msg("%s", hang_line(e.counted_ms, e.limit_s).text);
	xrLogger::FlushLog();
	return 0;
}

// The dump's name (or that there is none), after it.
DWORD WINAPI tell_dump(LPVOID data)
{
	const Evidence& e = *static_cast<const Evidence*>(data);
	Msg("%s", hang_dump_line(e.dumped ? coop::stack_report::file_name_of(e.dump) : "").text);
	xrLogger::FlushLog();
	return 0;
}

// Runs `work` on a thread of its own for `ms` at most (of the watcher's time: a dump stops the watcher's wait as well).
void bounded(LPTHREAD_START_ROUTINE work, Evidence& e, DWORD ms)
{
	if (const HANDLE helper = CreateThread(nullptr, 0, work, &e, 0, nullptr))
	{
		WaitForSingleObject(helper, ms);
		CloseHandle(helper);
	}
}

class Watchdog : public pureAppStart, public pureAppEnd
{
public:
	// The device loop starts: the main thread is the caller.
	void OnAppStart() override
	{
		coop_stack_report::install_crash_hook(); // a crash excuses a standing frame; the chain is complete by now
		if (m_thread.joinable())
			return;
		m_main_id = GetCurrentThreadId();
		m_main = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, m_main_id);
		m_stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
		if (m_stop)
			m_thread = std::thread([this] { run(); });
	}

	// The device loop ended: the shutdown that follows has no frames, and is no hang.
	void OnAppEnd() override
	{
		if (!m_thread.joinable())
			return;
		SetEvent(m_stop);
		m_thread.join();
		CloseHandle(m_stop);
		if (m_main)
			CloseHandle(m_main);
		m_stop = m_main = nullptr;
	}

private:
	void run()
	{
		while (WaitForSingleObject(m_stop, kLookMs) == WAIT_TIMEOUT)
		{
			const uint64_t now = steady_ms();
			const uint32_t limit = uint32_t(g_limit_s);
			const uint32_t standing = frames().standing_ms(now);
			// the excuses are looked up only for a stretch that outlasts a look
			const bool excuse = limit && standing >= kLookMs && excused(now - standing, now);
			if (m_clock.hung(now, standing, excuse, limit))
				close(m_clock.counted_ms(), limit);
		}
	}

	bool excused(uint64_t pass_ms, uint64_t now_ms) const
	{
		if (g_blocking.excuses(pass_ms, now_ms)) // the game announced blocking work in this pass (blocking_work)
			return true;
		if (IsDebuggerPresent() || coop_stack_report::crashed())
			return true;
		if (!g_loading_events.empty()) // read without a lock, as the stock freeze watcher reads it
			return true;
		if (!Device.b_is_Ready) // the device is being made or remade (vid_restart): its shaders may compile for long
			return true;
		GUITHREADINFO gui = {};
		gui.cbSize = sizeof(gui);
		if (GetGUIThreadInfo(m_main_id, &gui) &&
		    (gui.flags & (GUI_INMOVESIZE | GUI_INMENUMODE | GUI_POPUPMENUMODE | GUI_SYSTEMMENUMODE)))
			return true;
		bool dialog = false;
		EnumThreadWindows(m_main_id, find_dialog, reinterpret_cast<LPARAM>(&dialog));
		return dialog;
	}

	[[noreturn]] void close(u32 counted_ms, u32 limit_s)
	{
		static Evidence e; // not on the stack: the helpers may outlive their wait
		e.main = m_main;
		e.counted_ms = counted_ms;
		e.limit_s = limit_s;
		e.have_context = false;
		e.dumped = false;
		e.context.ContextFlags = CONTEXT_FULL;
		// Suspended only to read its registers: nothing between the two calls takes a lock the hung thread may hold.
		if (m_main && SuspendThread(m_main) != DWORD(-1))
		{
			e.have_context = GetThreadContext(m_main, &e.context) != FALSE;
			ResumeThread(m_main);
		}
		if (!coop_stack_report::path_next_to_log(e.dump, sizeof(e.dump), "hang", "mdmp"))
			e.dump[0] = '\0';
		bounded(tell, e, kLogWaitMs);
		if (e.dump[0])
			bounded(collect, e, kEvidenceWaitMs);
		bounded(tell_dump, e, kLogWaitMs);
		TerminateProcess(GetCurrentProcess(), kExitCode);
		for (;;)
			Sleep(INFINITE);
	}

	std::thread m_thread;
	HANDLE m_stop = nullptr;
	HANDLE m_main = nullptr;
	DWORD m_main_id = 0;
	HangClock m_clock;
};

// Made at install and never freed: the device's lists name it until the process ends.
Watchdog* g_watchdog = nullptr;
} // namespace

void blocking_work() { g_blocking.mark(steady_ms()); }

void install()
{
	if (g_watchdog)
		return;
	CMD4(CCC_Integer, "hang_watchdog_sec", &g_limit_s, 0, int(kHangMaxSec));
	g_watchdog = xr_new<Watchdog>();
	Device.seqAppStart.Add(g_watchdog);
	Device.seqAppEnd.Add(g_watchdog);
}
} // namespace coop_hang_watchdog
