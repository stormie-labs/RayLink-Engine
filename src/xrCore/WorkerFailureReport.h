#pragma once
#include "WorkerFailure.h"
#include <cstdlib>
#include <mutex>

namespace worker_failure
{
// A task scheduler can intercept a raised exception. Deliver the failing
// consumer's context directly to the engine filter, including its normal
// crash hooks, log, dump and dialog policy. Only one consumer may report.
[[noreturn]] inline void Report(unsigned code, const char* description, LONG (*filter)(EXCEPTION_POINTERS*, const char*))
{
    static std::once_flag reporting;
    std::call_once(reporting, [code, description, filter] {
        CONTEXT context{};
        RtlCaptureContext(&context);
        EXCEPTION_RECORD record{};
        record.ExceptionCode = static_cast<DWORD>(code);
        record.ExceptionFlags = EXCEPTION_NONCONTINUABLE;
#ifdef _WIN64
        record.ExceptionAddress = reinterpret_cast<void*>(context.Rip);
#else
        record.ExceptionAddress = reinterpret_cast<void*>(context.Eip);
#endif
        EXCEPTION_POINTERS info{&record, &context};
        filter(&info, description ? description : "Unrecoverable worker failure.");
        // The interactive filter can return EXCEPTION_CONTINUE_SEARCH. There
        // is no outer exception to continue searching for a handler.
        TerminateProcess(GetCurrentProcess(), static_cast<UINT>(code));
    });
    std::abort();
}
}
