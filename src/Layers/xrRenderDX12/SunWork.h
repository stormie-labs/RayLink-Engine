#pragma once
#include <chrono>
#include <cstdio>

namespace dx12::sun_work
{
// Wall time on the render thread, including waits exposed there. Worker
// durations and GPU time are never added. Repeated views share a frame row.
struct Sample
{
    long long ns{};
    unsigned calls{};

    void Add(long long elapsed) { ns += elapsed; ++calls; }
    long long Us() const { return calls ? (ns + 500) / 1000 : -1; }
};

struct Cascade
{
    Sample prepare, traverse, capture, map, accum;
    long long staticPackets{}, dynamicPackets{};
    bool queuesObserved{};
};

struct Work
{
    unsigned passes{}, farRestores{};
    Sample rays, blend, farDirect, farGraphics;
    Cascade cascades[3]{};
};

// MarkPass brackets the synchronous owner submission. Other threads never
// inherit the row, including workers dispatched by visibility or recording.
inline thread_local Work* current = nullptr;

inline void Mark(Work* row, bool begin)
{
    current = begin ? row : nullptr;
    if (current) ++current->passes;
}

// Count pass packets before a restore drains the graph. Separate sorted
// lists and grass are outside these queues. No packet data is traversed.
template<class Passes>
inline long long PacketCount(const Passes& passes)
{
    long long total = 0;
    for (const auto& priority : passes)
        for (const auto& queue : priority)
            total += static_cast<long long>(queue.size());
    return total;
}

template<class Graph>
inline void Queued(unsigned index, const Graph& graph)
{
    if (!current) return;
    auto& c = current->cascades[index];
    c.staticPackets += PacketCount(graph.mapStaticPasses);
    c.dynamicPackets += PacketCount(graph.mapDynamicPasses);
    c.queuesObserved = true;
}

inline void Restored(unsigned index)
{
    if (current && index == 2) ++current->farRestores;
}

class Span
{
    using Clock = std::chrono::steady_clock;
    Sample* sample;
    Clock::time_point start;
public:
    explicit Span(Sample* value) : sample(value) { if (sample) start = Clock::now(); }
    Span(const Span&) = delete;
    Span& operator=(const Span&) = delete;
    ~Span()
    {
        if (sample)
            sample->Add(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count());
    }
};

// Graphics creation can occur both inside and outside the direct call.
// Its inclusive duration overlaps farDirect and must never be added to it.
inline thread_local Sample* farGraphics = nullptr;

class Accum
{
    Span elapsed;
    Sample* previous;
public:
    explicit Accum(unsigned index)
        : elapsed(current ? &current->cascades[index].accum : nullptr), previous(farGraphics)
    {
        farGraphics = current && index == 2 ? &current->farGraphics : nullptr;
    }
    ~Accum() { farGraphics = previous; }
};

inline void PacketHeader(FILE* file)
{
    std::fputs(",sun_near_static_packets,sun_near_dynamic_packets"
               ",sun_middle_static_packets,sun_middle_dynamic_packets"
               ",sun_far_static_packets,sun_far_dynamic_packets"
               ",sun_far_accum_pso_creates,sun_far_accum_pso_create_us,sun_far_accum_direct_us", file);
}

inline void WritePackets(FILE* file, const Work& work)
{
    for (const auto& c : work.cascades)
        std::fprintf(file, ",%lld,%lld", c.queuesObserved ? c.staticPackets : -1LL,
            c.queuesObserved ? c.dynamicPackets : -1LL);
    const auto& graphics = work.farGraphics;
    const bool observed = work.cascades[2].accum.calls != 0;
    std::fprintf(file, ",%lld,%lld,%lld", observed ? static_cast<long long>(graphics.calls) : -1LL,
        graphics.calls ? graphics.Us() : (observed ? 0LL : -1LL), work.farDirect.Us());
}

inline void Header(FILE* file)
{
    std::fputs(",sun_passes,sun_rays_us", file);
    constexpr const char* names[] = {"near", "middle", "far"};
    for (auto name : names)
        std::fprintf(file, ",sun_%s_calls,sun_%s_prepare_us,sun_%s_traverse_us,sun_%s_capture_us"
                           ",sun_%s_map_us,sun_%s_accum_us", name, name, name, name, name, name);
    std::fputs(",sun_far_restores,sun_blend_calls,sun_blend_us", file);
}

inline void Write(FILE* file, const Work& work)
{
    const auto count = [&](unsigned value) { return work.passes ? static_cast<long long>(value) : -1LL; };
    std::fprintf(file, ",%u,%lld", work.passes, work.rays.Us());
    for (const auto& c : work.cascades)
        std::fprintf(file, ",%lld,%lld,%lld,%lld,%lld,%lld", count(c.prepare.calls), c.prepare.Us(),
            c.traverse.Us(), c.capture.Us(), c.map.Us(), c.accum.Us());
    std::fprintf(file, ",%lld,%lld,%lld", work.cascades[2].map.calls ? count(work.farRestores) : -1LL,
        count(work.blend.calls), work.blend.Us());
}
}

#ifdef RAYLINK_DX12
#define RL_SUN_ACCUM(index) ::dx12::sun_work::Accum rlSunAccum(index)
#define RL_SUN_SCOPE(field) ::dx12::sun_work::Span rlSunMeasure( \
    ::dx12::sun_work::current ? &::dx12::sun_work::current->field : nullptr)
#define RL_SUN_MEASURE(field, call) do { RL_SUN_SCOPE(field); call; } while (false)
#else
#define RL_SUN_ACCUM(index) ((void)0)
#define RL_SUN_SCOPE(field) ((void)0)
#define RL_SUN_MEASURE(field, call) call
#endif
