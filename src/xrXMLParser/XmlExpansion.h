#pragma once

#include <chrono>
#include <exception>

namespace xml_load
{
// A recursive include appends to the same writer. A separate document opened
// during expansion has its own writer and report, even on the same thread.
class Expansion final
{
    using Clock = std::chrono::steady_clock;
    inline static thread_local Expansion* active = nullptr;

    static bool Enabled()
    {
        static const bool enabled = [] {
            char flag[2];
            return GetEnvironmentVariableA("RAYLINK_XML_TIMINGS", flag, 2) == 1 && flag[0] == '1';
        }();
        return enabled;
    }

    Expansion* previous;
    CMemoryWriter* writer = nullptr;
    LPCSTR file;
    Clock::time_point start;
    unsigned offset;
    unsigned reads;
    unsigned long long bytes;
    int exceptions;

public:
    Expansion(CMemoryWriter& output, const IReader& input, LPCSTR name)
    {
        if (!Enabled()) return;
        if (active && active->writer == &output)
        {
            ++active->reads;
            active->bytes += input.length();
            return;
        }
        previous = active;
        writer = &output;
        file = name;
        offset = output.tell();
        reads = 1;
        bytes = input.length();
        exceptions = std::uncaught_exceptions();
        start = Clock::now();
        active = this;
    }

    Expansion(const Expansion&) = delete;
    Expansion& operator=(const Expansion&) = delete;

    ~Expansion()
    {
        if (!writer) return;
        active = previous;
        if (std::uncaught_exceptions() != exceptions) return;
        const double ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        Msg("* [XML-load] reads=%u source_bytes=%llu expanded_bytes=%u expand_ms=%.3f file=%s",
            reads, bytes, writer->tell() - offset, ms, file);
    }
};
}
