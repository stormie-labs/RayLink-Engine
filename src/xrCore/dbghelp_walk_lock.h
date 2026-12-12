// Anomaly Coop — the one lock of DbgHelp in the process. DbgHelp is single-threaded: the stack walk of the log (xrDebugNew.cpp
// LogStackTraceImpl), the crash's stack report and the hang watchdog's report and minidump (xrEngine/coop/coop_stack_report.cpp)
// each take it. xrCore owns it and exports it, so every module of the engine takes the same one. Recursive, because a crash
// may come on the thread that holds it (a walk that failed inside DbgHelp); timed, because its holder may wait for something
// the crashing thread holds: every caller bounds its wait and goes on without it, or without DbgHelp, after the bound.
#pragma once

#include <chrono>
#include <mutex>

// Never freed: a crash at exit takes it.
XRCORE_API std::recursive_timed_mutex& dbghelp_walk_lock();
