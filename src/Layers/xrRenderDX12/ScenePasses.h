#pragma once
#include "../../xrEngine/frame_trace_scope.h"
#include "SunWork.h"
#include "../xrRender/coop/lens_pass.h"
#ifdef RAYLINK_DX12
#include "Device.h"
#include "QueueSort.h"
#endif

namespace scene_pass
{
// CPU spans follow the capture order. Dynamic capture may observe state
// published by traversal and static capture, so the boundaries stay separate.
inline void Capture(CDSGraphManager& graph, CSector* sector, CFrustum& view)
{
    {
        RL_FRAME_SPAN(Portal);
        graph.traverse(sector, view, ::Device.vCameraPosition, ::Device.mFullTransform);
    }
    {
        RL_FRAME_SPAN(StaticView);
        graph.r_dsgraph_capture_static();
    }
    {
        RL_FRAME_SPAN(DynamicView);
        graph.r_dsgraph_capture_dynamic();
    }
}

#ifdef RAYLINK_DX12
class ScopedPass
{
    dx12::native::Pass pass;

public:
    explicit ScopedPass(dx12::native::Pass value) : pass(value) { dx12::MarkPass(pass, true); }
    ~ScopedPass() { dx12::MarkPass(pass, false); }
    ScopedPass(const ScopedPass&) = delete;
    ScopedPass& operator=(const ScopedPass&) = delete;
};

// Lights crosses several scopes. Combine must finish before the temporal
// scene closes. Those two passes need explicit endpoints.
#define RL_SCENE_PASS(name) scene_pass::ScopedPass scenePass##name(dx12::native::Pass::name)
#define RL_SCENE_MARK(name, begin) dx12::MarkPass(dx12::native::Pass::name, begin)
#else
#define RL_SCENE_PASS(name) ((void)0)
#define RL_SCENE_MARK(name, begin) ((void)0)
#endif
}
