#pragma once

#include "../../RayLinkFsr/Scene.h"
#ifdef RAYLINK_DX12
#include "../QueueDraw.h"
#endif

namespace coop_render
{
inline void opaque_local_shadow(light* source, const CFrustum& view, CDetailManager* details, bool decorative)
{
	// Only the retained opaque static queue can batch adjacent local shadow trees.
	auto& graph = source->GMLight;
#ifdef RAYLINK_DX12
	{
		PROF_EVENT("r_dsgraph_render_static");
		R_dsgraph::DrawQueues(graph.RGraph.mapStaticPasses, 0, false, true, R_dsgraph::ShadowMode::Local);
	}
#else
	graph.r_dsgraph_render_static(0, false);
#endif
	graph.r_dsgraph_render_dynamic(0, true);

	if (!details || !details->dtFS || ps_ssfx_grass_shadows.x < 3 || !psDeviceFlags2.test(rsGrassShadow))
		return;
	if (source->vis.distance > ps_ssfx_grass_shadows.z)
		return;
	u32 mask = 0xff;
	if (!view.testSphere(source->position, source->range * 0.6f, mask) || !source->flags.bShadow || decorative)
		return;

	details->fade_distance = -1;
	details->light_position.set(source->position);
	details->hw_Render(source);
}

inline void local_volume(CRenderTarget& target, light* source)
{
	const auto draw = [&]()
	{
		if (ps_pfx_volumetric_mode == 1)
			target.accum_volumetric_lv(source);
		else
			target.accum_volumetric(source);
	};
#ifdef USE_DX11
	if (RImplementation.o.ssfx_volumetric)
	{
		const float width = float(RayLinkFsr::SceneWidth());
		const float height = float(RayLinkFsr::SceneHeight());
		const auto scale = RImplementation.o.volsize;
		target.set_viewport_size(HW.pContext, width / scale, height / scale);
		draw();
		target.set_viewport_size(HW.pContext, width, height);
		return;
	}
#endif
	draw();
}
}
