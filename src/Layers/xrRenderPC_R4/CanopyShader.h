#pragma once

#include <string>
#include <string_view>

namespace dx12
{
inline bool CanopyEnabled()
{
    static const bool enabled = [] {
        char value[2]{};
        return GetEnvironmentVariableA("RAYLINK_DX12_CANOPY", value, 2) == 1 && value[0] == '1';
    }();
    return enabled;
}

// Called only for a digest-pinned vertex source. Select all per-tree inputs
// before any included wind helper sees them. Ordinary draws use instance 0.
inline std::string AdaptCanopy(std::string_view source)
{
    const auto sun = source.find("c_sun");
    const auto semi = source.find(';', sun);
    const auto main = source.find("main", semi);
    const auto args = source.find("(v_tree I)", main);
    const auto body = source.find('{', args);
    if (body == source.npos || source.find("SV_InstanceID") != source.npos)
        return {};

    std::string shader(source);
    shader.insert(body + 1, "\n    rl_select_canopy(rl_id);\n");
    shader.replace(args, sizeof("(v_tree I)") - 1, "(v_tree I, uint rl_id : SV_InstanceID)");
    shader.insert(semi + 1, R"(
uniform float4 rl_canopy_rows[63];
static float3x4 rl_world, rl_view;
static float4 rl_scale, rl_bias;
static float2 rl_sun;
void rl_select_canopy(uint id)
{
    rl_world = m_xform;
    rl_view = m_xform_v;
    rl_scale = c_scale;
    rl_bias = c_bias;
    rl_sun = c_sun;
    [branch] if (id > 0u && id < 8u)
    {
        uint r = (clamp(id, 1u, 7u) - 1u) * 9u;
        rl_world = float3x4(rl_canopy_rows[r], rl_canopy_rows[r+1], rl_canopy_rows[r+2]);
        rl_view = float3x4(rl_canopy_rows[r+3], rl_canopy_rows[r+4], rl_canopy_rows[r+5]);
        rl_scale = rl_canopy_rows[r+6];
        rl_bias = rl_canopy_rows[r+7];
        rl_sun = rl_canopy_rows[r+8].xy;
    }
}
#define m_xform rl_world
#define m_xform_v rl_view
#define c_scale rl_scale
#define c_bias rl_bias
#define c_sun rl_sun
)");
    shader += "\n#undef m_xform\n#undef m_xform_v\n#undef c_scale\n#undef c_bias\n#undef c_sun\n";
    return shader;
}
}
