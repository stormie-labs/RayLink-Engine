#pragma once

namespace dx12
{
// Names belong to the render target. Resolve against the currently bound
// table on every light, including after a shader change or device reset.
class LocalLightConstants
{
    shared_str position{"Ldynamic_pos"};
    shared_str color{"Ldynamic_color"};
    shared_str texgen{"m_texgen"};
    shared_str jitter{"m_texgen_J"};
    shared_str shadow{"m_shadow"};
    shared_str lightMap{"m_lmap"};
    shared_str subsurface{"sss_id"};

public:
    template<class Cache>
    void Apply(Cache& cache, const Fvector& pos, float attenuation, const Fvector& rgb, float specular,
        const Fmatrix& screen, const Fmatrix& noise, const Fmatrix& depth, const Fmatrix& map, int id)
    {
        cache.set_c(position, pos.x, pos.y, pos.z, attenuation);
        cache.set_c(color, rgb.x, rgb.y, rgb.z, specular);
        cache.set_c(texgen, screen);
        cache.set_c(jitter, noise);
        cache.set_c(shadow, depth);
        auto* rows = cache.get_c(lightMap);
        cache.set_ca(rows, 0, map._11, map._21, map._31, map._41);
        cache.set_ca(rows, 1, map._12, map._22, map._32, map._42);
        cache.set_c(subsurface, id);
    }
};
}
