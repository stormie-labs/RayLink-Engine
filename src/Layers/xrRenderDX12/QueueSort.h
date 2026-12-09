#pragma once
#include "ComparisonSwitch.h"
#include "OpaqueWork.h"
#include "../xrRender/ScenePackets.h"
#include "../xrRender/QueueDraw.h"
#include <algorithm>
#include <iterator>
#include <type_traits>

namespace dx12
{
// Only the main opaque pair owns this scope. Capture has finished appending
// dynamic packets. Static draws consume mapStaticPasses exclusively. The job
// moves plain packets in place, never following their scene or resource pointers.
class QueueSort
{
    using Packet = R_dsgraph::RenderPacket;
    using Pass = R_dsgraph::RenderQueue;
    static_assert(std::is_trivially_copyable_v<Packet>);

    static constexpr unsigned MinDynamic = 1024;
    static constexpr unsigned MinStatic = 64;
    static constexpr unsigned Parallel = R_dsgraph::ParallelPacketCount;

    Pass* dynamic;
    unsigned lastParallel;
    bool ready[SHADER_PASSES_MAX]{};
    // Destroy first so an exception during static drawing joins before ready expires.
    xr_task_group job{concurrency::cancellation_token::none()};

    QueueSort(Pass* passes, unsigned last) : dynamic(passes), lastParallel(last) {}

    static bool Enabled()
    {
        static const bool enabled = [] {
            char flag[2]{};
            return GetEnvironmentVariableA("RAYLINK_DX12_QUEUE_SORT", flag, sizeof(flag)) == 1 && flag[0] == '1';
        }();
        return enabled && !compare::Disabled(compare::Queue) && !::Device.m_SecondViewport.IsSVPFrame();
    }

    static bool Eligible(const Pass& queue)
    {
        return queue.size() >= MinDynamic && queue.size() < Parallel;
    }

    void Start()
    {
        job.run([passes = dynamic, sorted = &ready[0]] {
            for (unsigned i = 0; i < SHADER_PASSES_MAX; ++i)
            {
                if (!Eligible(passes[i])) continue;
                R_dsgraph::SortPackets(passes[i]);
                sorted[i] = true;
            }
        });
    }

public:
    void Sort(Pass& queue, unsigned pass, bool isStatic)
    {
        // Only dynamic consumption, after wait(), may read the completion flags.
        if (!isStatic && ready[pass]) return;
        R_dsgraph::SortPackets(queue);
        if (isStatic && pass == lastParallel) Start();
    }

    static opaque::Recording Record(QueueSort* pending, Pass& queue, unsigned pass, bool isStatic)
    {
        return opaque::Recording(isStatic, queue.size(), [&] {
            if (pending) pending->Sort(queue, pass, isStatic);
            else R_dsgraph::SortPackets(queue);
        });
    }

    static void Render(CDSGraphManager& graph)
    {
        auto& dynamicPasses = graph.RGraph.mapDynamicPasses[0];
        if (!Enabled() || !std::any_of(dynamicPasses.begin(), dynamicPasses.end(), Eligible))
            return graph.r_dsgraph_render_graph(0);

        // PPL can split equal keys differently depending on scheduling. Leave
        // every parallel sort on its original path and outside the overlap.
        unsigned last = SHADER_PASSES_MAX;
        size_t staticCount = 0;
        for (unsigned i = 0; i < SHADER_PASSES_MAX; ++i)
        {
            const auto count = graph.RGraph.mapStaticPasses[0][i].size();
            if (count >= Parallel) last = i;
            staticCount += count;
        }
        if (staticCount < MinStatic)
            return graph.r_dsgraph_render_graph(0);

        QueueSort sort(dynamicPasses.data(), last);
        if (last == SHADER_PASSES_MAX) sort.Start();
        {
            PROF_EVENT("r_dsgraph_render_static");
            R_dsgraph::DrawQueues(graph.RGraph.mapStaticPasses, 0, true, true, R_dsgraph::ShadowMode::None, &sort);
        }
        opaque::Wait(sort.job);
        {
            PROF_EVENT("r_dsgraph_render_dynamic");
            R_dsgraph::DrawQueues(graph.RGraph.mapDynamicPasses, 0, true, false, R_dsgraph::ShadowMode::None, &sort);
        }
        if (std::any_of(std::begin(sort.ready), std::end(sort.ready), [](bool applied) { return applied; }))
            compare::Observe(compare::Queue);
    }
};
}
