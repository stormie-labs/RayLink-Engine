// Anomaly Coop — the stack report next to a minidump (xrCoop/coop_stack_report_rules.h): a text file in the logs folder with
// the frames of one thread, module+offset always and the function and source line where the program's .pdb files are found
// beside it. A crash writes the report of the crashing thread from a hook in the crash handler chain of xrDebug, before the
// stock handler writes its minidump into the same folder; the hang watchdog (coop_hang_watchdog.h) writes the main thread's
// beside its own minidump. Only DbgHelp of Windows and the process's own memory are read; module paths are cut to file names.
// Every process does it the same way, in either mode. No stock file has a hook for it.
#pragma once

namespace coop_stack_report
{
// Main thread, at the start of the device loop: the crash hook joins the chain of xrDebug (the next hook is called after it).
void install_crash_hook();

// True once a crash is being handled in this process; any thread.
bool crashed();

// "<folder of the log>\<program>_<what>_<YYYYMMDD-HHMMSS>.<ext>"; false when there is no log path yet.
bool path_next_to_log(char* out, size_t size, const char* what, const char* ext);

// The report of `thread` from `context` into `path`, under the line `reason`; false when the file could not be written.
bool write(const char* path, const char* reason, HANDLE thread, const CONTEXT& context);

// A minidump of the whole process into `path` (no exception record); false when DbgHelp or the file failed.
bool write_minidump(const char* path);
} // namespace coop_stack_report
