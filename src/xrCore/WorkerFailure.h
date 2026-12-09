#pragma once

namespace worker_failure
{
// For an unrecoverable error on a thread that cannot safely inspect Lua.
// Supply a stable diagnostic string and a customer exception code for the dump.
[[noreturn]] XRCORE_API void Stop(unsigned code, const char* description);
}
