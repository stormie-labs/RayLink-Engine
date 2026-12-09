#pragma once

#include <windows.h>
#include <chrono>

struct D3D12_GRAPHICS_PIPELINE_STATE_DESC;

namespace dx12::pipeline_time
{
// PSOs are built on demand, often long after the level shader session ends.
// Keep recording-thread totals independent of that session and its lifetime.
inline const bool enabled = [] {
    char flag[2];
    return GetEnvironmentVariableA("RAYLINK_DX12_SHADER_TIMINGS", flag, 2) == 1 && flag[0] == '1';
}();

using Clock = std::chrono::steady_clock;
struct Cost
{
    unsigned calls{};
    double ms{};
    void Add(Clock::time_point start, Clock::time_point end = Clock::now())
    {
        ++calls;
        ms += std::chrono::duration<double, std::milli>(end - start).count();
    }
};

struct Stats
{
    Cost reflect, roots, lookup, graphics, compute, firstDraw;
    unsigned graphicsHits{}, computeHits{}, invalid{}, driverFailures{}, dropped{}, draws{}, localHits{};
    HRESULT lastFailure{};
};
inline thread_local Stats stats;

inline Clock::time_point Start() { return enabled ? Clock::now() : Clock::time_point{}; }

struct Timer
{
    Cost& cost;
    Clock::time_point start = Start();
    ~Timer() { if (enabled) cost.Add(start); }
};

// First draw is inclusive CPU time through recording the first nonempty draw
// for a PSO. Neither GPU completion nor presentation is implied.
template<class Log>
void Report(Log log)
{
    static thread_local unsigned frame{}, span{};
    ++frame;
    ++span;
    const auto& s = stats;
    const bool work = s.reflect.calls || s.roots.calls || s.graphics.calls || s.compute.calls ||
        s.firstDraw.calls || s.invalid || s.dropped;
    if (!work && (span < 120 || !(s.draws || s.localHits || s.graphicsHits || s.computeHits))) return;
    log("* [DX12-pso] thread=%lu frame=%u span=%u draws=%u first_draws=%u first_draw_cpu_ms=%.3f "
        "layout_reflect=%u layout_reflect_ms=%.3f roots=%u roots_ms=%.3f local_hits=%u "
        "lookup_inclusive_ms=%.3f graphics_hits=%u graphics_create=%u graphics_ms=%.3f compute_hits=%u compute_create=%u "
        "compute_ms=%.3f invalid_key=%u driver_failed=%u last_hr=0x%08x dropped=%u",
        GetCurrentThreadId(), frame, span, s.draws, s.firstDraw.calls, s.firstDraw.ms,
        s.reflect.calls, s.reflect.ms, s.roots.calls, s.roots.ms, s.localHits,
        s.lookup.ms, s.graphicsHits, s.graphics.calls, s.graphics.ms, s.computeHits, s.compute.calls,
        s.compute.ms, s.invalid, s.driverFailures, unsigned(s.lastFailure), s.dropped);
    stats = {};
    span = 0;
}

void ReportFrame();

// A fatal driver error may prevent the next Present from flushing the totals.
#if defined(RAYLINK_DX12) && !defined(RAYLINK_DX12_STANDALONE)
void ReportFailure(bool compute, const char* stage, HRESULT hr);
void ReportGraphicsFailure(HRESULT hr, const D3D12_GRAPHICS_PIPELINE_STATE_DESC&, unsigned topology) noexcept;
#else
inline void ReportFailure(bool, const char*, HRESULT) {}
inline void ReportGraphicsFailure(HRESULT, const D3D12_GRAPHICS_PIPELINE_STATE_DESC&, unsigned) noexcept {}
#endif
}
