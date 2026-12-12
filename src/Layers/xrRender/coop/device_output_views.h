#pragma once

namespace coop_render
{
// The lens copy matches the scene, DOF uses the scene size, and the secondary views copy the display image.
template <class Target>
void create_secondary_views(Target& target, u32 samples, u32 w, u32 h)
{
	lens_scene::create(target.coop_lens, target.rt_Generic_temp, samples);
	target.rt_dof.create(r2_RT_dof, w, h, RImplementation.o.dx11_hdr10 ? D3DFMT_A16B16G16R16F : D3DFMT_A8R8G8B8);
	const auto format = RImplementation.o.dx11_hdr10 ? D3DFMT_A2R10G10B10 : D3DFMT_A8R8G8B8;
	target.rt_secondVP.create(r2_RT_secondVP, Device.dwWidth, Device.dwHeight, format, 1);
	target.rt_ui_pda.create(r2_RT_ui, Device.dwWidth, Device.dwHeight, format);
}
}
