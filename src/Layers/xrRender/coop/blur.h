#pragma once

#include "../ScreenQuad.h"

namespace coop_render
{
inline void blur(CRenderTarget& target, ref_shader& shader, ref_geom& geometry)
{
	const float width = float(RayLinkFsr::SceneWidth());
	const float height = float(RayLinkFsr::SceneHeight());
#if defined(USE_DX10) || defined(USE_DX11)
	const float left = 0.f, top = 0.f, right = 1.f, bottom = 1.f;
#else
	const float left = 0.5f / width, top = 0.5f / height;
	const float right = (width + 0.5f) / width, bottom = (height + 0.5f) / height;
#endif

	// Each horizontal/vertical pair covers the same fractional scene rectangle.
	// Keep the original sampling coordinates even when the target rounds down.
	const auto pair = [&](int first, float scale, const ref_rt& scratch, const ref_rt& result, auto depth)
	{
		const float w = width * scale, h = height * scale;
		ScreenQuad quad(w, h, color_rgba(0, 0, 0, 255), geometry->vb_stride, left, top);
		for (int axis = 0; axis != 2; ++axis)
		{
			target.u_setrt(axis == 0 ? scratch : result, 0, 0, depth);
			RCache.set_CullMode(CULL_NONE);
			RCache.set_Stencil(FALSE);
			const u32 offset = quad.Upload(right, bottom);
			RCache.set_Element(shader->E[first + axis]);
			RCache.set_c("blur_params", axis == 0 ? 1.f : 0.f, axis == 0 ? 0.f : 1.f, w, h);
			RCache.set_Geometry(geometry);
			RCache.Render(D3DPT_TRIANGLELIST, offset, 0, 4, 0, 2);
		}
	};

#if defined(USE_DX10) || defined(USE_DX11)
	pair(0, 0.5f, target.rt_blur_h_2, target.rt_blur_2, nullptr);
	pair(2, 0.25f, target.rt_blur_h_4, target.rt_blur_4, nullptr);
	pair(4, 0.125f, target.rt_blur_h_8, target.rt_blur_8, nullptr);
#else
	pair(0, 0.5f, target.rt_blur_h_2, target.rt_blur_2, target.rt_blur_2_zb);
	pair(2, 0.25f, target.rt_blur_h_4, target.rt_blur_4, target.rt_blur_4_zb);
	pair(4, 0.125f, target.rt_blur_h_8, target.rt_blur_8, target.rt_blur_8_zb);
#endif
}
}
