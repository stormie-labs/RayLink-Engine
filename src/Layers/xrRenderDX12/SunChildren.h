#pragma once
#include <xmmintrin.h>

namespace dx12
{
// Full subtrees do less work per child. On short lists the extra pointer
// reads cost more than they hide, especially without a bounds test.
constexpr size_t MinPartialShadowChildren = 24;
constexpr size_t MinFullShadowChildren = 128;

// Shadow hierarchies often point to scattered visuals. Fetch the flags
// and bounds ahead of their tests without moving any visit across a sibling.
template<class Visit>
inline bool WalkShadowChildren(const xr_vector<IRenderVisual*>& children, Visit visit)
{
    constexpr size_t lookahead = 8;
    const auto fetch = [](IRenderVisual* child)
    {
        if (!child) return;
        _mm_prefetch(reinterpret_cast<const char*>(&child->flags), _MM_HINT_T0);
        _mm_prefetch(reinterpret_cast<const char*>(&static_cast<dxRender_Visual*>(child)->vis), _MM_HINT_T0);
    };
    const size_t count = children.size();
    size_t i = 0;
    if (count > lookahead)
    {
        for (size_t j = 0; j < lookahead; ++j)
            fetch(children[j]);
        for (; i < count - lookahead; ++i)
        {
            fetch(children[i + lookahead]);
            if (!visit(children[i])) return false;
        }
    }
    for (; i < count; ++i)
        if (!visit(children[i])) return false;
    return true;
}

inline bool VisitShadowChildren(CDSGraphManager& graph, const xr_vector<IRenderVisual*>& children,
    CFrustum& view, u32 planes)
{
    // Leave single-child wrappers to the stock loop, which carries the root flag.
    if (!graph.i_mask[CDSGraphManager::fl_shmap] || children.size() < MinPartialShadowChildren)
        return false;
    return WalkShadowChildren(children, [&](IRenderVisual* child)
    {
        graph.add_StaticNode(child, view, planes, false);
        return true;
    });
}

inline bool VisitShadowLeaves(CDSGraphManager& graph, const xr_vector<IRenderVisual*>& children)
{
    if (!graph.i_mask[CDSGraphManager::fl_shmap] || children.size() < MinFullShadowChildren)
        return false;
    return WalkShadowChildren(children, [&](IRenderVisual* child)
    {
        if (child) graph.add_leaf_Static(static_cast<dxRender_Visual*>(child));
        return true;
    });
}
}
