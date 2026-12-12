// The lens view of this frame: what the game asks for and whether the renderer is drawing it now. The game writes the request
// on the main thread before the frame renders (xrGame/coop/coop_pip.cpp); the renderer draws the lens view before the main
// view of the same frame (xrRender/coop/lens_pass.h); the main view's scope-lens materials then sample it
// (xrRender/coop/lens_scene.h).
#pragma once

namespace coop
{
namespace lens_view
{
struct Request
{
	bool wanted = false;
	float fov_deg = 0.f; // the lens camera's view angle, in the main camera's convention
	// Only scope-lens materials read the lens view, at their own screen position (xrRender/coop/lens_scene.h), and the lens is
	// settled in front of the eye: the renderer may spend the lens pass on the part of the angle about the centre (lens_pass.h).
	bool screen_lens = false;
};

ENGINE_API void ask(const Request& request);
ENGINE_API Request asked();

// True while the renderer draws the lens view. CRenderDevice::CSecondVPParams::IsSVPFrame answers true then, so every path
// that treats the second view apart (no temporal history, no screen-space caches, its own sun fit, no upscaler) does so for it.
ENGINE_API bool drawing();
ENGINE_API void set_drawing(bool on);

// The renderer in use draws the lens pass: it says so at each of its frames (set_renderer_draws_pass). A renderer that never says
// it keeps everything stock: the alternation of frames for the second view, and the game asks for no lens view.
ENGINE_API void set_renderer_draws_pass();
ENGINE_API bool renderer_draws_pass();

// Whether the stock second view takes every other frame now (xrCoop/coop_lens_rules.h frames_alternate): main-view caches that
// need continuous frames hold while this is false.
ENGINE_API bool frames_alternate(bool svp_active);

// The main view drew a material of the sorted scope-lens list (a lens that samples the frame behind it) in its last frame: the
// renderer says it once per main view, the game reads it in the next frame to let such a lens lead the zoom.
ENGINE_API void set_scope_lens_drawn(bool drawn);
ENGINE_API bool scope_lens_drawn();

// While the main view's scope-lens materials sample the lens view (xrRender/coop/lens_scene.h), the angle they read is the lens
// view's: material_fov answers the asked lens angle then and `device_fov` otherwise.
ENGINE_API void set_lens_materials(bool on);
ENGINE_API float material_fov(float device_fov);

// CSecondVPParams::IsSVPFrame's answer (xrCoop/coop_lens_rules.h): the lens pass while it draws; no alternated frame while the
// lens view is asked for and the renderer draws it; else the stock alternation of an active second view.
ENGINE_API bool second_view_frame(bool svp_active, u32 frame, u32 delay);
} // namespace lens_view
} // namespace coop
