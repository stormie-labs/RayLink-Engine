#pragma once
#include <typeinfo>

namespace R_dsgraph
{
// Keep the original portal order and plane masks. Most branches retain only
// a few views, even in a sector reached through many different doors.
class PortalViews
{
    struct Entry { u32 index, planes; };
    static constexpr u32 InlineCount = 8;
    Entry local[InlineCount];
    xr_vector<Entry> overflow;
    Entry* data = local;
    u32 count = 0;

    // A child cannot retain more views than its parent. Select the storage
    // once, before the plane loop, and reuse it across siblings.
    void Reset(u32 capacity)
    {
        count = 0;
        data = local;
        if (capacity > InlineCount)
        {
            if (overflow.size() < capacity) overflow.resize(capacity);
            data = overflow.data();
        }
    }

    template<class MaskAt>
    PortalViews(u32 size, MaskAt maskAt)
    {
        Reset(size);
        for (u32 i = 0; i < size; ++i)
            if (const u32 mask = maskAt(i)) data[count++] = {i, mask};
    }

public:
    PortalViews() = default;
    PortalViews(const PortalViews&) = delete;
    PortalViews& operator=(const PortalViews&) = delete;

    explicit PortalViews(const xr_vector<u32>& masks)
        : PortalViews(u32(masks.size()), [&](u32 i) { return masks[i]; }) {}

    explicit PortalViews(const xr_vector<CFrustum>& views)
        : PortalViews(u32(views.size()), [&](u32 i) { return views[i].getMask(); }) {}

    const Entry* begin() const { return data; }
    const Entry* end() const { return data + count; }

    EFC_Visible Classify(vis_data& vis, const xr_vector<CFrustum>& views, PortalViews* children) const
    {
        if (children) children->Reset(count);
        Entry* out = children ? children->data : nullptr;
        auto result = fcvNone;
        u32 leafPlanes;
        for (const auto& entry : *this)
        {
            if (entry.planes == u32(-1)) return fcvFully;
            // A partial hit can write its reduced mask directly into the
            // next free slot. A miss leaves that slot for the following view.
            u32& planes = children ? out->planes : leafPlanes;
            planes = entry.planes;
            const auto hit = views[entry.index].testSAABB(vis.sphere.P, vis.sphere.R, vis.box.data(), planes);
            if (hit == fcvNone) continue;
            // A leaf needs only one hit. A fully covering view admits all
            // descendants without applying further per-child plane tests.
            if (!children || hit == fcvFully) return hit;
            if (planes)
            {
                out->index = entry.index;
                ++out;
            }
            result = fcvPartial;
        }
        if (children) children->count = u32(out - children->data);
        return result;
    }
};

// Only partially covered hierarchies need special handling. Delegate all
// other hits to the same owner path as a fully visible single-frustum tree.
// That path owns HOM history, LOD transitions, deduplication and material queues.
inline void VisitPortals(CDSGraphManager& graph, IRenderVisual* input,
    const xr_vector<CFrustum>& views, const PortalViews& active, PortalViews& children)
{
    if (!input) return;
    const bool normal = graph.i_mask[CDSGraphManager::fl_normal];
    if (!normal && input->flags.test(IRenderVisualFlags::eNoShadow)) return;

    auto* visual = static_cast<dxRender_Visual*>(input);
    if (visual->Type != MT_HIERRARHY)
    {
        if (active.Classify(visual->vis, views, nullptr) != fcvNone)
            graph.add_leaf_Static(visual);
        return;
    }

    const auto hit = active.Classify(visual->vis, views, &children);
    if (hit == fcvNone) return;
    if (hit == fcvFully)
    {
        graph.add_leaf_Static(visual);
        return;
    }
#if RENDER != R_R1
    if (normal)
#endif
        if (!RImplementation.HOM.visible(visual->vis)) return;

    // One scratch list per sibling group. Each classification resets the
    // logical length while retaining any overflow storage for the next child.
    PortalViews next;
    for (auto* child : static_cast<FHierrarhyVisual*>(visual)->children)
        VisitPortals(graph, child, views, children, next);
}

inline void VisitSector(CDSGraphManager& graph, IRenderVisual* root,
    const xr_vector<CFrustum>& views, const xr_vector<u32>& masks)
{
    PortalViews active(masks), children;
    VisitPortals(graph, root, views, active, children);
}

inline void VisitSector(CDSGraphManager& graph, IRenderVisual* root, const xr_vector<CFrustum>& views)
{
    // Overrides receive the complete mask vector, including zero entries.
    if (typeid(graph) != typeid(CDSGraphManager))
    {
        xr_vector<u32> masks;
        masks.reserve(views.size());
        for (const auto& view : views) masks.push_back(view.getMask());
        graph.add_Static_MultiFrustum(root, views, masks);
        return;
    }
    PortalViews active(views), children;
    VisitPortals(graph, root, views, active, children);
}
}
