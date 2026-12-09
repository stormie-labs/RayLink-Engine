#pragma once

template<bool> class FixedConvexVolume;
Fvector3 wform(Fmatrix& matrix, Fvector3 const& point);

namespace sun
{
inline void prepare_sun_rays(xr_vector<sun::ray>& rays, const Fvector3 (&points)[8], const int (&faces)[6][4])
{
    Fmatrix full, inverse;
    full.mul(Device.mProject, Device.mView);
    D3DXMatrixInverse((D3DXMATRIX*)&inverse, 0, (D3DXMATRIX*)&full);
    FPU::m64r();
    rays.clear();
    for (int p = 0; p < 4; ++p)
    {
        Fvector3 near_p = wform(inverse, points[faces[4][p]]);
        Fvector3 edge_vec = wform(inverse, points[faces[5][p]]);
        edge_vec.sub(near_p);
        edge_vec.normalize();
        rays.emplace_back(near_p, edge_vec);
    }
    FPU::m24r();
}

// Caster planes and the rays handed to the next cascade must use the final
// placement. The legacy viewport adjustment still needs the original shift.
template<bool Debug>
inline Fvector fit_caster(cascade& current, FixedConvexVolume<Debug>& volume,
    const Fmatrix& projection, const Fvector& up, [[maybe_unused]] const Fmatrix& inverse,
    [[maybe_unused]] unsigned resolution)
{
    current.cull_planes.clear();
    Fvector shift;
    const bool aligned = volume.align_caster_model(shift);
    Fvector position = volume.light_ray.P;
    position.add(shift);
    Fmatrix view;
    view.build_camera_dir(position, volume.light_ray.D, up);
    current.cull_xform.mul(projection, view);
#ifdef RAYLINK_DX12
    current.grid.fit(Device.m_SecondViewport.IsSVPFrame(), Device.vCameraPosition,
        resolution, current.cull_xform, inverse, shift);
#endif
    if (aligned)
        volume.compute_caster_model_fixed(current.cull_planes, shift, current.size, current.reset_chain);
    return shift;
}
}
