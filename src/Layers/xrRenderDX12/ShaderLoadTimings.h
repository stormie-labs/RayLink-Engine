#pragma once

#ifdef RAYLINK_DX12
#include <windows.h>
#include <chrono>
#include <cstdint>

namespace dx12::shader_load
{
inline bool Enabled(const char* name)
{
    char flag[2];
    return GetEnvironmentVariableA(name, flag, 2) == 1 && flag[0] == '1';
}

struct Cost
{
    uint32_t calls{};
    double ms{};
};

// Times are inclusive on the thread building the level materials.
// Creation includes reflection. Cache reads stop before creation.
struct Stats
{
    Cost sourceLookup, variants, cache, create, reflect, validate, compile, textures, bumpWait;
    uint32_t generatedHits{}, packageHits{}, absent{}, truncated{}, sourceMismatch{}, bytecodeMismatch{};
    uint32_t rejected{}, compileFailures{}, compiledRejected{};
    uint32_t requests{}, misses{}, earlyReads{};
};

inline thread_local Stats* active = nullptr;
inline thread_local bool earlyBump = false;
inline bool EarlyBump() { return earlyBump; }

class Session
{
    bool running = false;

public:
    Stats stats;
    bool early{}, timing{};

    void Begin()
    {
        static const bool useEarly = Enabled("RAYLINK_DX12_EARLY_BUMP");
        static const bool measure = Enabled("RAYLINK_DX12_SHADER_TIMINGS");
        early = useEarly;
        timing = measure;
        earlyBump = early;
        active = timing ? &stats : nullptr;
        running = true;
    }

    void End()
    {
        if (running)
        {
            active = nullptr;
            earlyBump = false;
            running = false;
        }
    }

    ~Session() { End(); }
};

inline void Count(uint32_t Stats::*field)
{
    if (active) ++(active->*field);
}

class Timer
{
    using Clock = std::chrono::steady_clock;
    Cost* cost;
    Clock::time_point start{};

public:
    explicit Timer(Cost Stats::*field) : cost(active ? &(active->*field) : nullptr)
    {
        if (cost) start = Clock::now();
    }

    void Discard() { cost = nullptr; }

    void Stop()
    {
        if (!cost) return;
        ++cost->calls;
        cost->ms += std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        cost = nullptr;
    }

    ~Timer() { Stop(); }
};
}

#define RL_SHADER_TIME(name, field) dx12::shader_load::Timer name(&dx12::shader_load::Stats::field)
#define RL_SHADER_STOP(name) name.Stop()
#define RL_SHADER_COUNT(field) dx12::shader_load::Count(&dx12::shader_load::Stats::field)
#else
#define RL_SHADER_TIME(name, field) ((void)0)
#define RL_SHADER_STOP(name) ((void)0)
#define RL_SHADER_COUNT(field) ((void)0)
#endif
