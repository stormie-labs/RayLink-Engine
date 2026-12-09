#pragma once
#include <string>
#include <string_view>

namespace dx12
{
inline bool MatchesShaderDigest(std::string_view source, std::string_view digest);

// The seasonal pixel stage omits the two positions that precede SV_Position
// in the vertex output. Restore their slots and write motion using the pack's
// own projection convention. Keep its lighting, snow and alpha tests intact.
template<class Read>
std::string AdaptLodMotion(std::string_view source, std::string_view rule, Read read)
{
    auto line = [&] {
        const auto end = rule.find('\n');
        auto value = rule.substr(0, end);
        rule.remove_prefix(end == rule.npos ? rule.size() : end + 1);
        if (!value.empty() && value.back() == '\r') value.remove_suffix(1);
        return value;
    };
    if (line() != "lod_motion" || !MatchesShaderDigest(source, line())) return {};
    for (const char* dependency : {"lod.vs", "screenspace_mvectors.h", "gbuffer_stage.h"})
        if (!MatchesShaderDigest(read(dependency), line())) return {};
    if (!rule.empty()) return {};

    const auto position = source.find("SV_Position;");
    const auto result = source.find("return O;");
    if (position == source.npos || result == source.npos || position >= result ||
        source.rfind("SV_Position;") != position || source.rfind("return O;") != result)
        return {};
    const auto before = source.rfind('\n', position);
    if (before == source.npos) return {};

    std::string shader(source);
    shader.insert(result, "O.velocity = ssfx_mv_calc(I.rl_current, I.rl_previous, 0, 0);\n");
    shader.insert(before + 1, "float4 rl_current : VEL_CURRENT;\nfloat4 rl_previous : VEL_PREVIOUS;\n");
    return shader;
}
}
