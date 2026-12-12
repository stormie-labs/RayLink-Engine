// The lens view drawn inside the frame: when the game asks for it (xrEngine/coop/coop_lens_view.h), the scene draws once more
// through the same pipeline, before the main view, with the camera narrowed to the lens angle. The frustum, the LOD and the sun
// fit follow the narrow camera, so the lens view is culled by its own view. The image lands in $user$viewport2 (the texture lens
// shaders sample), its scene colour before the tonemap in the lens target the scope-lens materials sample (lens_scene.h), and the
// main view draws after it in the same frame: no frame is given up to the second view.
// The lens view shows the world and never the hands: the pass captures no HUD and draws no item UI (r4_R_render.cpp). A HUD drawn
// here would land in the lens scene the scope lenses sample, enlarged and shifted by their own zoom, outside the eyepiece.
// Under an upscaler the scene is drawn smaller than the display the scope lenses sample: when only such lenses read the lens view
// and the lens is settled, the pass draws the part of the lens angle about the centre (its cover), so the eyepiece gets more
// scene pixels; the main view stretches it back (lens_scene.h compose). $user$viewport2 then holds that part.
//
// While the pass draws, IsSVPFrame() answers true: the paths that keep the second view apart (temporal history, screen-space
// caches, the upscaler) keep this pass apart too. What the main view owns is held or put back around the pass: its grass lists,
// its light visibility, its per-frame marks and its adaptation steps. Whatever integrates the frame's time step while it draws
// (rain drops, cloud shadows, the noise of the post-process, the smoothed lighting of objects) asks coop::lens_view::drawing()
// and steps with the main view alone; Device.fTimeDelta itself stays the frame's. Without a request nothing here runs and the
// frame is the stock one. A renderer without this pass keeps everything stock (coop_lens_view.h renderer_draws_pass).
#pragma once

#include "../../../xrEngine/IGame_Persistent.h"
#include "../../../xrEngine/CustomHUD.h"
#include "../../../xrEngine/coop/coop_lens_view.h"
#include "../../../xrCoop/coop_pip_rules.h"

#include <utility>

// Friend of CRenderTarget (r4_rendertarget.h): the main view's per-frame marks and adaptation steps, which the lens pass holds
// and hands back. The bloom and luminance adaptation step once per draw of the scene: the main view keeps its own step.
struct coop_lens_marks
{
	float bloom_factor;
	float luminance_adapt;

	template <class Target>
	static coop_lens_marks hold(const Target& t)
	{
		return {t.f_bloom_factor, t.f_luminance_adapt};
	}

	// Also: the accumulator's first clear goes back to the main view (the rain's normals are drawn into it before it), and the
	// luminance pool the lens draw swapped is swapped back (the main view adapts from its own history).
	template <class Target>
	void give_back(Target& t) const
	{
		t.f_bloom_factor = bloom_factor;
		t.f_luminance_adapt = luminance_adapt;
		t.dwAccumulatorClearMark = 0;
		std::swap(t.rt_LUM_pool[0], t.rt_LUM_pool[1]);
	}
};

namespace coop_render
{
namespace lens_pass
{
// One camera of the frame, as the renderer reads it from Device.
struct Camera
{
	float fov;
	Fmatrix project;
	Fmatrix full;
	Fmatrix inv_full;
};

inline Camera main_camera()
{
	return {Device.fFOV, Device.mProject, Device.mFullTransform, Device.mInvFullTransform};
}

inline Camera lens_camera(const Camera& main, float fov)
{
	Camera lens = main;
	const float k = coop::pip::projection_scale(main.fov, fov);
	lens.fov = fov;
	lens.project._11 *= k;
	lens.project._22 *= k;
	lens.full.mul(lens.project, Device.mView);
	D3DXMatrixInverse((D3DXMATRIX*)&lens.inv_full, 0, (D3DXMATRIX*)&lens.full);
	return lens;
}

inline void use_camera(const Camera& c)
{
	Device.fFOV = c.fov;
	Device.mProject = c.project;
	Device.mFullTransform = c.full;
	Device.mInvFullTransform = c.inv_full;
	RCache.set_xform_project(c.project);
}

// What the main view owns and the lens pass must leave as it found: the grass (its visible lists are built once per frame for the
// main camera and emptied
// by drawing: the lens view draws no grass and keeps its lists and its shadows' lists whole) and each light's visibility test
// (its query reads the depth of the view that issues it: whatever the lens pass reads or issues, the main view gets its own state
// back, and its own next test begins the query anew).
class Held
{
	BOOL details;
	float grass_shadows;
	xr_vector<std::pair<light*, light::_vis>>& lights;

	static xr_vector<std::pair<light*, light::_vis>>& light_store()
	{
		static xr_vector<std::pair<light*, light::_vis>> store; // main thread; reused, it grows to the level's light count
		return store;
	}

public:
	template <class Renderer>
	explicit Held(Renderer& r)
		: details(psDeviceFlags.is(rsDetails)), grass_shadows(ps_ssfx_grass_shadows.x), lights(light_store())
	{
		lights.clear();
		for (light* L : r.v_all_lights)
			lights.emplace_back(L, L->vis);
		psDeviceFlags.set(rsDetails, FALSE);
		ps_ssfx_grass_shadows.x = 0.f;
	}

	~Held()
	{
		psDeviceFlags.set(rsDetails, details);
		ps_ssfx_grass_shadows.x = grass_shadows;
		for (const auto& kept : lights)
			kept.first->vis = kept.second;
	}

	Held(const Held&) = delete;
	Held& operator=(const Held&) = delete;
};

// The lights the lens render collected into the frame's light package are given back: the main render collects them for its view.
template <class Renderer>
void return_lights(Renderer& r)
{
	for (light* L : r.v_all_lights)
		L->frame_render = 0;
}

// Called first in the renderer's Render(). Draws the lens view when it is asked for and the scene is up; returns at once inside
// its own Render() and on every frame without a request.
template <class Renderer>
void draw(Renderer& r)
{
	if (coop::lens_view::drawing())
		return;
	coop::lens_view::set_renderer_draws_pass();
	const coop::lens_view::Request asked = coop::lens_view::asked();
	if (!asked.wanted || !g_pGameLevel || !g_hud || r.m_bFirstFrameAfterReset)
		return;
	if (g_pGamePersistent && (g_pGamePersistent->OnRenderPPUI_query() ||
		(g_pGamePersistent->m_pMainMenu && g_pGamePersistent->m_pMainMenu->CanSkipSceneRendering())))
		return;

	// The pass changes Device's camera, which other threads read while the frame renders: the game thread (the
	// scheduler, Lua: world2ui, the actor's pickup frustum), the Lua GC steps, the bones and the main view's occlusion and grass
	// lists. Each of them is a task of Device.secondary_tasks, the frame starts them all before it renders and joins them after
	// (CRenderDevice frame: secondary_tasks.wait() after End). Joining here first means no other thread reads the camera while it
	// is narrowed; the frame's own join then finds nothing left. The cost, only while the lens view is up: the main thread waits
	// for the game thread before it renders. The Lua GC steps run while the frame renders (EngineThreading.cpp: while
	// Device.isRendering); the main thread does not render while it waits, so the flag is down for the wait and the GC task stops
	// after its current step instead of spending its whole step budget on the wait.
	Device.isRendering = false;
	Device.secondary_tasks.wait();
	Device.isRendering = true;
	// The occlusion of the main camera (already drawn by its task when that runs; else here): the lens frustum lies inside the
	// main one from the same eye, so the main view's occlusion is right for it too.
	r.HOM.MT_RENDER();

	// A scene smaller than the display the scope lenses sample spends its pixels on the part of the lens angle a settled lens
	// shows; the main view stretches it back over that part (lens_scene.h compose).
	const float cover = coop::pip::lens_cover(asked.screen_lens, r.Target->rt_Generic_temp->dwHeight, r.Target->coop_lens.rt->dwHeight);
	r.Target->coop_lens.cover = cover;
	const Camera main = main_camera();
	const coop_lens_marks marks = coop_lens_marks::hold(*r.Target);
	{
		Held held(r);
		use_camera(lens_camera(main, coop::pip::cover_fov(asked.fov_deg, cover)));
		coop::lens_view::set_drawing(true);
		r.Calculate();
		r.Render();
		r.RenderToTarget(Renderer::rtSVP);
		coop::lens_view::set_drawing(false);
		use_camera(main);
	}
	return_lights(r);
	marks.give_back(*r.Target);
	// The main view's own LOD and discard thresholds (r_ssaDISCARD and the rest follow Device.fFOV), its sector and its lights.
	r.Calculate();
}
} // namespace lens_pass
} // namespace coop_render
