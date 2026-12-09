#pragma once
#include <algorithm>
#include <memory>
#include <new>
#include "SunChildren.h"

namespace dx12::static_view
{
// The render owner enters between traversal and dynamic capture.
// Until the synchronous join, sector children, bounds and planes are immutable.
// A lane owns its preorder range. Repeated pointers are separate visits.
constexpr unsigned MaxLanes = 4;
constexpr unsigned MaxVisits = 32768;
constexpr unsigned MinCandidates = 16384;

struct Visit
{
    dxRender_Visual* visual;
    unsigned end; // Zero delegates a leaf, LOD or fully covered subtree to the stock traversal.
};

struct Lane
{
    Visit visits[MaxVisits];
    unsigned count;
    bool complete;

    template<bool Shadow = false>
    bool Collect(IRenderVisual* input, const CFrustum& view, u32 planes)
    {
        if (!input || (Shadow && input->flags.test(IRenderVisualFlags::eNoShadow))) return true;
        auto* visual = static_cast<dxRender_Visual*>(input);
        const auto& bounds = visual->vis;
        auto center = bounds.sphere.P;
        const auto hit = view.testSAABB(center, bounds.sphere.R, bounds.box.data(), planes);
        if (hit == fcvNone) return true;
        // A partial shadow branch has no HOM decision to replay.
        if constexpr (Shadow)
            if (hit == fcvPartial && visual->Type == MT_HIERRARHY)
                return WalkShadowChildren(static_cast<FHierrarhyVisual*>(visual)->children,
                    [&](IRenderVisual* child) { return Collect<true>(child, view, planes); });
        if (count == MaxVisits) return false;
        auto& visit = visits[count++];
        visit = {visual, 0};
        if (hit == fcvPartial && visual->Type == MT_HIERRARHY)
        {
            for (auto* child : static_cast<FHierrarhyVisual*>(visual)->children)
                if (!Collect<Shadow>(child, view, planes)) return false;
            visit.end = count;
        }
        return true;
    }

    // Check exactly what the owner consumes, including the skip target of each
    // potentially occluded branch. Verification never calls HOM or queues a draw.
    template<bool Shadow = false>
    bool Matches(IRenderVisual* input, const CFrustum& view, u32 planes, unsigned& cursor) const
    {
        if (!input || (Shadow && input->flags.test(IRenderVisualFlags::eNoShadow))) return true;
        auto* visual = static_cast<dxRender_Visual*>(input);
        const auto& bounds = visual->vis;
        auto center = bounds.sphere.P;
        const auto hit = view.testSAABB(center, bounds.sphere.R, bounds.box.data(), planes);
        if (hit == fcvNone) return true;
        if constexpr (Shadow)
        {
            if (hit == fcvPartial && visual->Type == MT_HIERRARHY)
            {
                for (auto* child : static_cast<FHierrarhyVisual*>(visual)->children)
                    if (!Matches<true>(child, view, planes, cursor)) return false;
                return true;
            }
        }
        if (cursor >= count || visits[cursor].visual != visual) return false;
        const unsigned end = visits[cursor++].end;
        if (hit != fcvPartial || visual->Type != MT_HIERRARHY) return end == 0;
        for (auto* child : static_cast<FHierrarhyVisual*>(visual)->children)
            if (!Matches<Shadow>(child, view, planes, cursor)) return false;
        return end == cursor;
    }

    void Apply(CDSGraphManager& graph) const
    {
        unsigned cursor = 0;
        while (cursor < count)
        {
            const auto& visit = visits[cursor++];
            if (!visit.end)
                graph.add_leaf_Static(visit.visual);
            else if (!RImplementation.HOM.visible(visit.visual->vis))
                cursor = visit.end;
        }
    }
};

// Bound the eligibility probe even for small sectors. Count direct children
// without touching their bounds, then sample only the first few deeper branches.
inline unsigned Candidates(const xr_vector<IRenderVisual*>& children)
{
    constexpr unsigned LeafSample = 4;
    unsigned leaves = 0, count = unsigned(children.size());
    for (auto* input : children)
    {
        if (count >= MinCandidates) break;
        auto* child = static_cast<dxRender_Visual*>(input);
        if (child && child->Type == MT_HIERRARHY)
            count += Candidates(static_cast<FHierrarhyVisual*>(child)->children);
        else if (++leaves == LeafSample)
            break;
    }
    return count;
}

inline unsigned Setting(const char* name)
{
    char value[2]{};
    if (GetEnvironmentVariableA(name, value, sizeof(value)) != 1 || value[0] < '1' || value[0] >= '0' + int(MaxLanes))
        return 0;
    return unsigned(value[0] - '0');
}

template<bool Shadow>
inline bool Batch(CDSGraphManager& graph, const xr_vector<IRenderVisual*>& children,
    const CFrustum& view, u32 planes, unsigned workers)
{
    if (children.size() < 2 || Candidates(children) < MinCandidates)
        return false;

    static const bool verify = Setting("RAYLINK_DX12_STATIC_VERIFY") == 1;
    static const std::unique_ptr<Lane[]> storage(new (std::nothrow) Lane[workers + 1]);
    if (!storage)
    {
        static bool warned = false;
        if (!warned) Msg("! DX12 static visibility allocation failed, using serial traversal");
        warned = true;
        return false;
    }
    Lane* lanes = storage.get();
    const unsigned count = (std::min)(workers + 1, unsigned(children.size()));
    const auto boundary = [&](unsigned i) { return size_t(children.size()) * i / count; };
    for (unsigned i = 0; i < count; ++i)
        lanes[i].complete = false;

    const unsigned ownerFp = _mm_getcsr();
    xr_parallel_for(0u, count, [&](unsigned i)
    {
        // Pool threads can use different rounding and denormal modes.
        const unsigned saved = _mm_getcsr();
        _mm_setcsr(ownerFp);
        auto& lane = lanes[i];
        lane.count = 0;
        auto j = boundary(i);
        const auto end = boundary(i + 1);
        while (j < end && lane.Collect<Shadow>(children[j], view, planes)) ++j;
        lane.complete = j == end;
        _mm_setcsr(saved);
    });

    // No owner effects until every range fits. On overflow the original walk
    // still owns every HOM update, dedup marker, LOD decision and material queue.
    unsigned total = 0;
    for (unsigned i = 0; i < count; ++i)
    {
        if (!lanes[i].complete)
        {
            static bool warned = false;
            if (!warned) Msg("! DX12 static visibility incomplete batch, using serial traversal (limit=%u)", MaxVisits);
            warned = true;
            return false;
        }
        total += lanes[i].count;
    }

    if (verify)
    {
        static bool reported = false, failed = false;
        for (unsigned i = 0; i < count; ++i)
        {
            const auto& lane = lanes[i];
            unsigned cursor = 0;
            auto j = boundary(i);
            const auto end = boundary(i + 1);
            while (j < end && lane.Matches<Shadow>(children[j], view, planes, cursor)) ++j;
            if (j != end || cursor != lane.count)
            {
                if (!failed)
                    Msg("! DX12 static visibility mismatch lane=%u visit=%u", i, cursor);
                failed = true;
                return false;
            }
        }
        if (!reported)
            Msg("* DX12 %s visibility first match lanes=%u visits=%u", Shadow ? "sun" : "static", count, total);
        reported = true;
        return false;
    }

    static bool applied = false;
    if (!applied)
        Msg("* DX12 %s visibility first batch lanes=%u visits=%u", Shadow ? "sun" : "static", count, total);
    applied = true;
    for (unsigned i = 0; i < count; ++i)
        lanes[i].Apply(graph);
    return true;
}

inline bool TryChildren(CDSGraphManager& graph, const xr_vector<IRenderVisual*>& children,
    const CFrustum& view, u32 planes)
{
    static const unsigned workers = Setting("RAYLINK_DX12_STATIC_WORKERS");
    static const unsigned sunWorkers = Setting("RAYLINK_DX12_SUN_WORKERS");
    const bool normal = graph.i_mask[CDSGraphManager::fl_normal];
    const bool shadow = graph.i_mask[CDSGraphManager::fl_shmap];
    if (workers && normal && !shadow && &graph == &RImplementation.GMBase &&
        RImplementation.phase == RImplementation.PHASE_NORMAL && !::Device.m_SecondViewport.IsSVPFrame())
        return Batch<false>(graph, children, view, planes, workers);

    // Shadow traversal checks eNoShadow only until a fully covered subtree.
    // Keep that subtree, LOD, shared materials and all queue writes on the owner.
    if (sunWorkers && shadow && !normal && RImplementation.phase == RImplementation.PHASE_SMAP &&
        !::Device.m_SecondViewport.IsSVPActive() && !::Device.m_SecondViewport.IsSVPFrame())
        for (auto& cascade : RImplementation.m_sun_cascades)
            if (&graph == &cascade.GMCascade)
                return Batch<true>(graph, children, view, planes, sunWorkers);
    return false;
}

inline bool VisitChildren(CDSGraphManager& graph, const xr_vector<IRenderVisual*>& children,
    CFrustum& view, u32 planes, bool root)
{
    return (root && TryChildren(graph, children, view, planes)) ||
        VisitShadowChildren(graph, children, view, planes);
}
}
