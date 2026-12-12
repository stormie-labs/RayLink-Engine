#pragma once

#include <windows.h>
#include <atomic>
#include <chrono>

struct D3D12_GRAPHICS_PIPELINE_STATE_DESC;
struct D3D12_SHADER_BYTECODE;

namespace dx12::pipeline_time
{
// PSOs are built on demand, often long after the level shader session ends.
// Keep recording-thread totals independent of that session and its lifetime.
inline const bool enabled = [] {
    char flag[2];
    return GetEnvironmentVariableA("RAYLINK_DX12_SHADER_TIMINGS", flag, 2) == 1 && flag[0] == '1';
}();

using Clock = std::chrono::steady_clock;
// worst is the longest single call: one slow creation can be the whole spike of a frame.
struct Cost
{
    unsigned calls{};
    double ms{}, worst{};
    void Add(Clock::time_point start, Clock::time_point end = Clock::now())
    {
        ++calls;
        const double spent = std::chrono::duration<double, std::milli>(end - start).count();
        ms += spent;
        if (spent > worst) worst = spent;
    }
};

struct Stats
{
    // heaps: descriptor heap pairs created when a list exhausts its current pair.
    Cost reflect, roots, lookup, graphics, compute, firstDraw, heaps;
    unsigned graphicsHits{}, computeHits{}, invalid{}, driverFailures{}, dropped{}, draws{}, localHits{}, relinked{};
    // storeHits: first lookups served by a pipeline the store worker created ahead of time.
    unsigned storeHits{};
    HRESULT lastFailure{};
};
inline thread_local Stats stats;

// The store worker's progress for this device lifetime. Written by the worker, read by the report.
struct Warm
{
    // expired: created ahead and released unclaimed. compacted: rewrites of the file from this run's pipelines.
    std::atomic<unsigned> stored{}, created{}, cachedBlobs{}, refusedBlobs{}, failed{}, written{}, dropped{};
    std::atomic<unsigned> expired{}, compacted{};
    std::atomic<bool> done{};
    void Reset()
    {
        stored = created = cachedBlobs = refusedBlobs = failed = written = dropped = expired = compacted = 0;
        done = false;
    }
};
inline Warm warm;

inline Clock::time_point Start() { return enabled ? Clock::now() : Clock::time_point{}; }

struct Timer
{
    Cost& cost;
    Clock::time_point start = Start();
    ~Timer() { if (enabled) cost.Add(start); }
};

// First draw is inclusive CPU time through recording the first nonempty draw
// for a PSO. Neither GPU completion nor presentation is implied.
// gap_ms is the interval since the previous Present on this thread, which holds the work of the line. A line is
// written for a frame with creation work, so a spike in the frame graph can be matched to the creations in it.
template<class Log>
void Report(Log log)
{
    static thread_local unsigned frame{}, span{};
    static thread_local Clock::time_point previous{};
    const auto now = Clock::now();
    const double gap = previous == Clock::time_point{} ? 0.0 : std::chrono::duration<double, std::milli>(now - previous).count();
    previous = now;
    ++frame;
    ++span;
    const auto& s = stats;
    const bool work = s.reflect.calls || s.roots.calls || s.graphics.calls || s.compute.calls ||
        s.firstDraw.calls || s.invalid || s.dropped || s.heaps.calls || s.relinked || s.storeHits;
    if (!work && (span < 120 || !(s.draws || s.localHits || s.graphicsHits || s.computeHits))) return;
    log("* [DX12-pso] thread=%lu frame=%u span=%u gap_ms=%.3f draws=%u first_draws=%u first_draw_cpu_ms=%.3f "
        "layout_reflect=%u layout_reflect_ms=%.3f roots=%u roots_ms=%.3f roots_max_ms=%.3f local_hits=%u "
        "lookup_inclusive_ms=%.3f graphics_hits=%u graphics_create=%u graphics_ms=%.3f graphics_max_ms=%.3f "
        "compute_hits=%u compute_create=%u compute_ms=%.3f compute_max_ms=%.3f heaps=%u heaps_ms=%.3f relinked=%u "
        "store_hits=%u warm_stored=%u warm_created=%u warm_cached_blobs=%u warm_refused_blobs=%u warm_failed=%u "
        "warm_done=%d store_written=%u store_dropped=%u warm_expired=%u store_compacted=%u invalid_key=%u driver_failed=%u last_hr=0x%08x dropped=%u",
        GetCurrentThreadId(), frame, span, gap, s.draws, s.firstDraw.calls, s.firstDraw.ms,
        s.reflect.calls, s.reflect.ms, s.roots.calls, s.roots.ms, s.roots.worst, s.localHits,
        s.lookup.ms, s.graphicsHits, s.graphics.calls, s.graphics.ms, s.graphics.worst,
        s.computeHits, s.compute.calls, s.compute.ms, s.compute.worst, s.heaps.calls, s.heaps.ms, s.relinked,
        s.storeHits, warm.stored.load(), warm.created.load(), warm.cachedBlobs.load(), warm.refusedBlobs.load(),
        warm.failed.load(), int(warm.done.load()), warm.written.load(), warm.dropped.load(),
        warm.expired.load(), warm.compacted.load(), s.invalid, s.driverFailures, unsigned(s.lastFailure), s.dropped);
    stats = {};
    span = 0;
}

void ReportFrame();

// A fatal driver error may prevent the next Present from flushing the totals.
#if defined(RAYLINK_DX12) && !defined(RAYLINK_DX12_STANDALONE)
void ReportFailure(bool compute, const char* stage, HRESULT hr);
void ReportGraphicsFailure(HRESULT hr, const D3D12_GRAPHICS_PIPELINE_STATE_DESC&, unsigned topology) noexcept;
// This machine's pipeline store in the game's application data, or false without one.
bool PipelineStore(char* path, size_t size);
// Once per producer and pixel shader pair whose signatures D3D12 refuses to link.
void ReportLink(bool repaired, const D3D12_SHADER_BYTECODE& producer, const D3D12_SHADER_BYTECODE& pixel,
    const char* detail) noexcept;
#else
inline void ReportFailure(bool, const char*, HRESULT) {}
inline void ReportGraphicsFailure(HRESULT, const D3D12_GRAPHICS_PIPELINE_STATE_DESC&, unsigned) noexcept {}
inline void ReportLink(bool, const D3D12_SHADER_BYTECODE&, const D3D12_SHADER_BYTECODE&, const char*) noexcept {}
inline bool PipelineStore(char*, size_t) { return false; }
#endif
}
