#pragma once

#include "../ScreenQuad.h"

namespace coop_render
{
inline void contact_blur(CRenderTarget& target, ref_shader& passes, ref_geom& geometry)
{
	ScreenQuad quad(float(RayLinkFsr::SceneWidth()), float(RayLinkFsr::SceneHeight()),
		color_rgba(255, 255, 255, 255), geometry->vb_stride);
	const auto bind = [&](const ref_rt& output, unsigned pass)
	{
		target.u_setrt(output, nullptr, nullptr, nullptr);
		RCache.set_CullMode(CULL_NONE);
		RCache.set_Stencil(FALSE);
		RCache.set_Element(passes->E[pass]);
	};
	const auto draw = [&]()
	{
		RCache.set_Geometry(geometry);
		RCache.Render(D3DPT_TRIANGLELIST, quad.Upload(), 0, 4, 0, 2);
	};

	bind(target.rt_ssfx, 0);
#ifdef RAYLINK_DX12
	RayLinkFsr::BindContactHistory(target.lighting.contactHistory, 0);
#endif
	RCache.set_c("m_current", target.Matrix_current);
	RCache.set_c("m_previous", target.Matrix_previous);
	RCache.set_c("ssfx_sss", ps_ssfx_sss);
	draw();

	bind(target.rt_ssfx_temp, 1);
	RCache.set_c("blur_setup", 0, 1, 0, 0);
	draw();

#ifdef RAYLINK_DX12
	// Only the first draw reads history. The final pass can replace it directly.
	bind(target.rt_ssfx_sss, 2);
#else
	bind(target.rt_ssfx_temp2, 2);
#endif
	RCache.set_c("blur_setup", 1, 0, 2, 0);
	draw();

#ifndef RAYLINK_DX12
	HW.pContext->CopyResource(target.rt_ssfx_sss->pTexture->surface_borrow(),
		target.rt_ssfx_temp2->pTexture->surface_borrow());
#endif
}
}
