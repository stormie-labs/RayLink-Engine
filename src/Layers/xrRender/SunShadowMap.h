#pragma once
#include "../xrRenderDX12/SunWork.h"
#ifdef RAYLINK_DX12
#include "../xrRenderDX12/SunShadowPass.h"
#endif

namespace sun
{
template<class Cascades>
inline void reset_shadow_grids([[maybe_unused]] Cascades& cascades)
{
#ifdef RAYLINK_DX12
    for (auto& cascade : cascades)
        cascade.grid = {};
#endif
}

inline void draw_translucent(CRenderTarget& target, light& source, CDSGraphManager& graph)
{
    source.X.D.transluent = TRUE;
    target.phase_smap_direct_tsh(&source, SE_SUN_FAR);
    graph.r_dsgraph_render_graph(1);
    graph.r_dsgraph_render_sorted();
}

// Consume only this cascade's captured queues. The caller always accumulates
// lighting, including when a previous far depth replaces the draw.
inline void draw_shadow_map(CRender& render, u32 index, light& source)
{
    RL_SUN_SCOPE(cascades[index].map);
    auto& current = render.m_sun_cascades[index];
    auto& graph = current.GMCascade;
    const auto& queues = graph.RGraph;
    const bool opaque = !queues.mapStaticPasses[0][0].empty() || !queues.mapDynamicPasses[0][0].empty();
    const bool forward = !queues.mapStaticPasses[1][0].empty() || !queues.mapDynamicPasses[1][0].empty() ||
        !queues.mapStaticSorted.Sorted.empty() || !queues.mapDynamicSorted.Sorted.empty();
    source.X.D.combine = current.cull_xform;

#ifdef RAYLINK_DX12
    ShadowPass history(*render.Target);
    if (history.restore(render, index, source, opaque, forward))
    {
        dx12::sun_work::Restored(index);
        return;
    }
#endif
    if (!opaque && !forward)
        return;

    render.Target->phase_smap_direct(&source, SE_SUN_FAR);
    RCache.set_xform_world(Fidentity);
    RCache.set_xform_view(Fidentity);
    RCache.set_xform_project(source.X.D.combine);
#ifdef RAYLINK_DX12
    ShadowPass::submit(graph);
#else
    graph.r_dsgraph_render_graph(0);
#endif

    if (psDeviceFlags2.test(rsGrassShadow) && index <= ps_ssfx_grass_shadows.x)
    {
        render.Details->fade_distance = dm_fade * dm_fade * ps_ssfx_grass_shadows.y;
        render.Details->Render();
    }

    source.X.D.transluent = FALSE;
    if (forward)
        draw_translucent(*render.Target, source, graph);
#ifdef RAYLINK_DX12
    history.save(current);
#endif
}
}
