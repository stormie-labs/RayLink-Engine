// The lens pass against the stock second view, pure: the lens pass drawn inside the frame replaces the stock alternation of frames
// only where the renderer draws that pass; elsewhere everything stays stock. A stock lens (the second view, a scope-lens material)
// leads the zoom through that pass, and the scope-lens materials sample its scene colour only in the frame it was drawn.
// xrEngine/coop/coop_lens_view.h feeds it the state.
#pragma once

#include <cstdint>

namespace coop
{
namespace lens_view
{
// Whether the stock second view still takes every other frame: it is active and the lens pass does not draw it inside the frame
// (nothing asked, or a renderer without the pass). Main-view caches keyed on continuous frames hold only while this is false.
inline bool frames_alternate(bool svp_active, bool asked, bool renderer_draws)
{
	return svp_active && !(asked && renderer_draws);
}

// drawing: the renderer draws the lens pass now. svp_active, frame, delay: the stock second view (CSecondVPParams). asked: the game
// asks for the lens view this frame. renderer_draws: the renderer in use draws the lens pass (it says so itself).
inline bool second_view_frame(bool drawing, bool svp_active, bool asked, bool renderer_draws, uint32_t frame, uint32_t delay)
{
	if (drawing)
		return true;
	if (delay == 0 || !frames_alternate(svp_active, asked, renderer_draws))
		return false;
	return frame % delay == 0;
}

// Whether the weapon's optic takes over from the stock path: it has one and the renderer draws the lens pass. Without the pass
// everything stays stock: no lens view asked, no look scale, no shader lanes.
inline bool lens_ready(bool has_optic, bool renderer_draws)
{
	return has_optic && renderer_draws;
}

// Whether a weapon without an optic of its own still has a lens to draw the zoom through: its lens samples the stock second view,
// or its scope drew a scope-lens material last frame (a material of the sorted scope-lens list samples the frame behind it). A
// weapon whose zoom shows a 2D overlay hides its model, so its lens material is not what the player looks through.
inline bool stock_lens(bool second_view, bool scope_lens_drawn, bool zoom_overlay)
{
	return second_view || (scope_lens_drawn && !zoom_overlay);
}

// Whether a stock lens's view is drawn this frame: the stock second view is up while the weapon turns into its aim
// (CWeapon::UpdateSecondVP); a lens material showed the stock zoom, which narrows the camera while the player zooms.
inline bool stock_lens_up(bool second_view, bool aimed, bool zoomed)
{
	return second_view ? aimed : zoomed;
}

constexpr uint32_t kNoFrame = 0xFFFFFFFFu;

// Whether the scope-lens materials of the main view sample the lens view's scene colour instead of the main frame's: the lens view
// was captured in this frame (captured_frame), the main view draws now (not the lens pass) and there is a scope lens to draw.
inline bool redirect_scene(bool drawing, uint32_t captured_frame, uint32_t frame, bool scope_lenses)
{
	return !drawing && captured_frame == frame && scope_lenses;
}

// The view angle a material reads (ogse_c_screen.x): the lens angle while the scope-lens materials sample the lens view, else the
// main camera's.
inline float material_fov(bool lens_materials, float device_fov, float lens_fov)
{
	return lens_materials ? lens_fov : device_fov;
}
} // namespace lens_view
} // namespace coop
