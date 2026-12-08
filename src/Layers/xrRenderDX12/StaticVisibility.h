#pragma once
#include <algorithm>
#include <memory>
#include <new>
#include <xmmintrin.h>

namespace dx12::static_view
{
// Only the main graph owner enters here, between traversal and dynamic capture.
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

    bool Collect(IRenderVisual* input, const CFrustum& view, u32 planes)
    {
        if (!input) return true;
        auto* visual = static_cast<dxRender_Visual*>(input);
        const auto& bounds = visual->vis;
        auto center = bounds.sphere.P;
        const auto hit = view.testSAABB(center, bounds.sphere.R, bounds.box.data(), planes);
        if (hit == fcvNone) return true;
        if (count == MaxVisits) return false;
        auto& visit = visits[count++];
        visit = {visual, 0};
        if (hit == fcvPartial && visual->Type == MT_HIERRARHY)
        {
            for (auto* child : static_cast<FHierrarhyVisual*>(visual)->children)
                if (!Collect(child, view, planes)) return false;
            visit.end = count;
        }
        return true;
    }

    // Check exactly what the owner consumes, including the skip target of each
    // potentially occluded branch. Verification never calls HOM or queues a draw.
    bool Matches(IRenderVisual* input, const CFrustum& view, u32 planes, unsigned& cursor) const
    {
        if (!input) return true;
        auto* visual = static_cast<dxRender_Visual*>(input);
        const auto& bounds = visual->vis;
        auto center = bounds.sphere.P;
        const auto hit = view.testSAABB(center, bounds.sphere.R, bounds.box.data(), planes);
        if (hit == fcvNone) return true;
        if (cursor >= count || visits[cursor].visual != visual) return false;
        const unsigned end = visits[cursor++].end;
        if (hit != fcvPartial || visual->Type != MT_HIERRARHY) return end == 0;
        for (auto* child : static_cast<FHierrarhyVisual*>(visual)->children)
            if (!Matches(child, view, planes, cursor)) return false;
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

inline bool TryChildren(CDSGraphManager& graph, const xr_vector<IRenderVisual*>& children,
    const CFrustum& view, u32 planes)
{
    static const unsigned workers = Setting("RAYLINK_DX12_STATIC_WORKERS");
    if (!workers || &graph != &RImplementation.GMBase || !graph.i_mask[CDSGraphManager::fl_normal] ||
        graph.i_mask[CDSGraphManager::fl_shmap] || RImplementation.phase != RImplementation.PHASE_NORMAL ||
        Device.m_SecondViewport.IsSVPFrame() ||
        children.size() < 2 || Candidates(children) < MinCandidates)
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
        while (j < end && lane.Collect(children[j], view, planes)) ++j;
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
            while (j < end && lane.Matches(children[j], view, planes, cursor)) ++j;
            if (j != end || cursor != lane.count)
            {
                if (!failed)
                    Msg("! DX12 static visibility mismatch lane=%u visit=%u", i, cursor);
                failed = true;
                return false;
            }
        }
        if (!reported)
            Msg("* DX12 static visibility first match lanes=%u visits=%u", count, total);
        reported = true;
        return false;
    }

    static bool applied = false;
    if (!applied)
        Msg("* DX12 static visibility first batch lanes=%u visits=%u", count, total);
    applied = true;
    for (unsigned i = 0; i < count; ++i)
        lanes[i].Apply(graph);
    return true;
}
}
