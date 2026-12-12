#pragma once

#include "../../RayLinkFsr/Scene.h"

namespace coop_render
{
// The menu uses an output scene without temporal accumulation because it draws UI at display resolution.
template <class Draw>
void render_menu_scene(Draw draw)
{
#ifdef RAYLINK_DX12
	RayLinkFsr::BeginScene(false);
#endif
	draw();
#ifdef RAYLINK_DX12
	RayLinkFsr::EndScene(false);
#endif
}
}
