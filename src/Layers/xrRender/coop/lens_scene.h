// The lens view's scene colour for the main view's scope lenses. A material of the sorted scope-lens list (flagged scopelense)
// draws the image behind its lens from $user$generic_temp, the frame's scene colour before the tonemap, and reads the zoom from
// the view angle (ogse_c_screen.x). When the lens view is drawn inside the frame (lens_pass.h), its own pass copies that scene
// colour into the lens target at the point where it fills generic_temp. When the main view then draws its scope lenses,
// generic_temp is bound from the lens target and the angle they read is the lens angle: the lens shows the view at the lens
// angle, sharp and at full size, while the main camera keeps its own angle. Every other material, and every frame without the
// lens view, keeps the main frame's generic_temp and angle.
//
// The lenses sample at their screen position, so what they sample has the display's size. A scene drawn smaller than the
// display (an upscaler) would leave the lens a few scene pixels wide: there the lens pass draws only the part of the lens angle
// about the centre where a settled lens sits (lens_pass.h, its cover), and the main view stretches that image into the centre
// of a display-size target, over the main view's own scene stretched to the lens angle for the rest of the screen. A scene at
// the display's size binds the lens view's copy as it is.
#pragma once

#include "../../../xrEngine/coop/coop_lens_view.h"
#include "../../../xrCoop/coop_lens_rules.h"
#include "../../../xrCoop/coop_pip_rules.h"
#include "../../RayLinkFsr/Scene.h"

namespace coop_render
{
namespace lens_scene
{
constexpr const char* kTarget = "$user$coop_lens_scene";
constexpr const char* kView = "$user$coop_lens_view";

// Owned by the render target (CRenderTarget::coop_lens), so it is released and created again with the target.
struct Scene
{
	ref_rt rt; // what the scope lenses sample: the display's size; the view itself when the scene has the display's size
	ref_rt view; // the lens view's scene colour: generic_temp's size, format and samples, so one copy fills it
	STextureList unbound; // empty: binding it unbinds every texture stage, and the next material binds its textures anew
	u32 captured = coop::lens_view::kNoFrame; // the frame whose lens view `view` holds
	float cover = 1.f; // the part of the lens angle (of its half-angle tangent) the lens view holds about the centre
};

inline void create(Scene& lens, ref_rt& source, u32 samples)
{
	lens.view.create(kView, source->dwWidth, source->dwHeight, source->fmt, samples);
	const bool smaller = samples == 1 && (source->dwWidth < Device.dwWidth || source->dwHeight < Device.dwHeight);
	if (smaller)
		lens.rt.create(kTarget, Device.dwWidth, Device.dwHeight, source->fmt, 1);
	else
		lens.rt = lens.view;
	lens.captured = coop::lens_view::kNoFrame;
	lens.cover = 1.f;
}

// The lens pass has just filled generic_temp with its scene colour (before the tonemap): the lens view keeps it for the main view.
template <class RenderTarget>
void capture(RenderTarget& t)
{
	HW.pContext->CopyResource(t.coop_lens.view->pTexture->surface_borrow(), t.rt_Generic_temp->pTexture->surface_borrow());
	t.coop_lens.captured = Device.dwFrame;
}

// The main view has just filled generic_temp with its own scene colour. The display-size target gets that scene stretched to the
// lens angle (the screen the lens view does not cover) and the lens view stretched over its cover about the centre. False: the
// target holds no lens view, the lenses keep the main frame's generic_temp.
template <class RenderTarget>
bool compose(RenderTarget& t)
{
	Scene& lens = t.coop_lens;
	if (lens.rt == lens.view)
		return true;
#ifdef RAYLINK_DX12
	const u32 width = lens.rt->dwWidth;
	const u32 height = lens.rt->dwHeight;
	const float to_lens = coop::pip::projection_scale(Device.fFOV, coop::lens_view::asked().fov_deg);
	if (lens.cover < 1.f &&
		!RayLinkFsr::StretchCentred(t.rt_Generic_temp->pTexture->get_SRView(), lens.rt->pRT, width, height, to_lens))
		return false;
	return RayLinkFsr::StretchCentred(lens.view->pTexture->get_SRView(), lens.rt->pRT, width, height, lens.cover);
#else
	return false; // only an upscaled scene is smaller than the display
#endif
}

// Lives from the fill of generic_temp to the end of the scope-lens draw. In the lens pass it takes the scene colour; in the main
// view it says whether a scope lens is drawn (the game lets such a lens lead the zoom) and, after this frame's lens view, binds the
// lens target for generic_temp and reports the lens angle until it ends. The texture and constant tables bound before and after
// are dropped, so no material keeps the other image or angle from the cache of the backend.
class Scope
{
	CTexture* temp = nullptr; // generic_temp while it is bound from the lens target
	xr_delegate<void(u32)> kept; // generic_temp's own bind
	STextureList* unbound = nullptr;

	template <class RenderTarget>
	void redirect(RenderTarget& t)
	{
		temp = &*t.rt_Generic_temp->pTexture;
		kept = temp->bind;
		temp->bind = xr_make_delegate(&*t.coop_lens.rt->pTexture, &CTexture::apply_normal);
		unbound = &t.coop_lens.unbound;
		RCache.set_Textures(unbound);
		RCache.set_Constants(static_cast<R_constant_table*>(nullptr));
		coop::lens_view::set_lens_materials(true);
	}

public:
	template <class Renderer, class RenderTarget>
	Scope(Renderer& r, RenderTarget& t)
	{
		// Fill the scene copy first so the lens captures the current view and the main view has its own fallback.
		HW.pContext->CopyResource(t.rt_Generic_temp->pTexture->surface_borrow(), t.rt_Generic_0->pTexture->surface_borrow());
		const bool drawing = coop::lens_view::drawing();
		const bool scope_lenses = !r.GMBase.RGraph.mapScopeHUDSorted.empty();
		if (drawing)
			capture(t);
		else
			coop::lens_view::set_scope_lens_drawn(scope_lenses);
		if (coop::lens_view::redirect_scene(drawing, t.coop_lens.captured, Device.dwFrame, scope_lenses) && compose(t))
			redirect(t);
	}

	~Scope()
	{
		if (!temp)
			return;
		temp->bind = kept;
		coop::lens_view::set_lens_materials(false);
		RCache.set_Textures(unbound);
		RCache.set_Constants(static_cast<R_constant_table*>(nullptr));
	}

	Scope(const Scope&) = delete;
	Scope& operator=(const Scope&) = delete;
};
} // namespace lens_scene
} // namespace coop_render
