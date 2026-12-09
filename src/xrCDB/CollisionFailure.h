#pragma once
#include "../xrCore/WorkerFailure.h"

namespace collision_failure
{
// Customer exception codes. The same value identifies the cause in the log
// and in the exception stream of the engine's normal minidump.
enum class Code : unsigned
{
    None = 0,
    Indices = 0xE0524301u,
    Tree = 0xE0524302u
};

inline const char* Describe(Code code)
{
    switch (code)
    {
    case Code::Indices: return "Cannot build mandatory collision geometry: allocation of triangle indices failed.";
    case Code::Tree: return "Cannot build mandatory collision geometry: collision tree construction failed.";
    default: return nullptr;
    }
}

[[noreturn]] inline void Stop(Code code)
{
    worker_failure::Stop(unsigned(code), Describe(code));
}
}
