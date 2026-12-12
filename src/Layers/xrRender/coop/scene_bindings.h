#pragma once

#include "../../RayLinkFsr/Scene.h"
#include "../../../xrEngine/coop/coop_lens_view.h"

namespace coop_render
{
// The shader receives scene dimensions because upscaling can draw at a different resolution than the display.
inline void bind_scene_resolution(R_constant* constant)
{
	RCache.set_c(constant, (float)RayLinkFsr::SceneWidth(), (float)RayLinkFsr::SceneHeight(),
		1.0f / (float)RayLinkFsr::SceneWidth(), 1.0f / (float)RayLinkFsr::SceneHeight());
}

// The lens runs without TAA, so it clears the dithering flag. The temporal upscaler owns its jitter and keeps the flag.
inline bool bind_unjittered_view(R_constant* constant, const Fvector4& taa)
{
	const bool lens = coop::lens_view::drawing();
#if defined(USE_DX11)
	const bool temporal_upscaler = RayLinkFsr::Temporal();
#else
	constexpr bool temporal_upscaler = false;
#endif
	if (!lens && !temporal_upscaler)
		return false;
	RCache.set_c(constant, 0.f, 0.f, lens ? 0.f : taa.x, taa.w);
	return true;
}
}
