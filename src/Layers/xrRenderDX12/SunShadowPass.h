#pragma once
#include "Device.h"
#include "../xrRender/QueueDraw.h"
#include "../RayLinkFsr/Scene.h"
#include "../../xrEngine/coop/coop_lens_view.h"
#include <chrono>

namespace sun
{
inline void report_history(const FarSun& history)
{
    dx12::SetFarSunTimings(history.frames, history.saved, history.reused, history.failures);
}

// One instance spans one captured graph. FarSun owns the cross-frame depth
// and cadence. A rejected far view still reaches restore to invalidate reuse.
class ShadowPass
{
    CRenderTarget& target;
    dx12::scene::Image* depth;
    FarSunView view{};
    decltype(RCache.stat.polys) before{};

public:
    explicit ShadowPass(CRenderTarget& owner)
        : target(owner), depth(owner.rt_smap_depth ? owner.rt_smap_depth->pSurface : nullptr)
    {
    }

    bool restore(CRender& render, u32 index, light& source, bool opaque, bool forward)
    {
        // The far cascade kept across frames belongs to the main camera. The lens pass draws its own and leaves the
        // cache, its cadence and its pending copy untouched.
        if (coop::lens_view::drawing())
        {
            before = RCache.stat.polys;
            return false;
        }
        auto& cascades = render.m_sun_cascades;
        if (index != 2 || cascades.size() != 3)
            return false;

        auto& cascade = cascades[index];
        const auto& options = render.o;
        view.enabled = opaque && !forward && render.pOutdoorSector && !cascade.cull_planes.empty() &&
            options.HW_smap && !options.Tshadows && !options.sunfilter && !options.noshadows &&
            !coop::lens_view::frames_alternate(Device.m_SecondViewport.IsSVPActive()) &&
            !Device.m_SecondViewport.IsSVPFrame() &&
            !(psDeviceFlags2.test(rsGrassShadow) && index <= ps_ssfx_grass_shadows.x);
        view.frame = Device.dwFrame;
        view.ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        view.position = Device.vCameraPosition;
        view.direction = Device.vCameraDirection;
        view.up = Device.vCameraTop;
        view.sun = source.direction;
        view.projection = Device.mProject;
        view.fov = Device.fFOV;
        view.width = RayLinkFsr::SceneWidth();
        view.height = RayLinkFsr::SceneHeight();
        view.nearSize = cascades[0].size;
        view.middleSize = cascades[1].size;
        view.farSize = cascade.size;
        view.resolution = options.smapsize;
        view.quality = ps_r_sun_quality;
        view.shafts = cascade.reset_chain;
        view.minmax = target.use_minmax_sm_this_frame();
        if (!target.lighting.farSun.restore(*HW.pContext, depth, view, cascade.xform))
        {
            before = RCache.stat.polys;
            return false;
        }

        // Match the queues drained by submit. The copied depth must travel
        // with its original transform through the normal accumulation pass.
        auto& graph = cascade.GMCascade.RGraph;
        graph.clear_graph<false>(graph.mapStaticPasses, 0);
        graph.clear_graph<false>(graph.mapDynamicPasses, 0);
        cascade.cull_xform = cascade.xform;
        source.X.D.combine = cascade.xform;
        source.X.D.transluent = FALSE;
        RCache.set_Stencil(FALSE);
        RCache.set_xform_world(Fidentity);
        RCache.set_xform_view(Fidentity);
        RCache.set_xform_project(cascade.xform);
        return true;
    }

    static void submit(CDSGraphManager& graph)
    {
        R_dsgraph::DrawQueues(graph.RGraph.mapStaticPasses, 0, true, true, R_dsgraph::ShadowMode::Sun);
        graph.r_dsgraph_render_dynamic(0);
    }

    void save(const cascade& current)
    {
        if (view.enabled && RCache.stat.polys != before)
            target.lighting.farSun.save(*HW.pContext, depth, HW.m_pAdapter, view, current.xform);
    }
};
}
