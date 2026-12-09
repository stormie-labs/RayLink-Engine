#pragma once

#include <initializer_list>
#include <string>
#include <string_view>

namespace dx12
{
inline bool MatchesShaderDigest(std::string_view source, std::string_view digest);

inline constexpr char DetailStill[] = "deffer_detail_s_flat.vs";
inline constexpr char DetailWave[] = "deffer_detail_w_flat.vs";
inline constexpr char DetailPixelRule[] = "deffer_base_aref_flat.ps.dx12";
inline constexpr char DetailMotionRule[] = "deffer_base_aref_flat.ps.dx12.detail";

inline std::string DetailPositions(std::string source, bool wave)
{
    // Both producers project a world-space position with an identity world
    // transform. Motion needs unjittered clip coordinates from both cameras.
    constexpr std::string_view projected = "\tO.hpos \t\t= Pp;";
    constexpr std::string_view jitter = "O.hpos.xy = ssfx_taa_jitter(O.hpos);";
    const auto pos = source.find(projected);
    if (pos == source.npos || source.rfind(projected) != pos || source.find("O.vel_") != source.npos)
        return {};
    if (!wave)
    {
        const auto offset = source.find(jitter);
        if (offset == source.npos || offset < pos || offset != source.rfind(jitter)) return {};
        source.insert(pos + projected.size(), "\n\tO.vel_curr = O.hpos;\n\tO.vel_prev = mul(m_vp_prev, pos);");
        return source;
    }

    // Reuse the pack's bend function on the undeformed position and the
    // previous wave supplied by hw_Render_dump. Leave the current bend intact.
    constexpr std::string_view bend = "\tpos\t\t=";
    const auto start = source.find(bend);
    if (start >= pos || source.rfind(bend) != start || source.find("ssfx_taa_jitter") != source.npos)
        return {};
    source.insert(pos + projected.size(), R"(
    O.vel_curr = O.hpos;
    O.vel_prev = mul(m_vp_prev, rl_previous);
    O.hpos.xy = ssfx_taa_jitter(O.hpos);)");
    source.insert(start, R"(
    float4 rl_previous = pos;
    float rl_strength = H * calc_cyclic(dot(pos, wave_prev));
    rl_previous.xz += calc_xz_wave(dir2D_prev.xz * rl_strength, frac);
)");
    source.insert(0, "#include \"screenspace_mvectors.h\"\nuniform float4 wave_prev, dir2D_prev;\n");
    return source;
}

// The same alpha-tested pixel shader consumes both detail variants. Select
// all three from validated sources so a packaged stage cannot undo the fix.
template<class Read>
std::string AdaptDetailMotion(std::string_view file, std::string_view entry, Read read)
{
    const auto storage = read(DetailMotionRule);
    auto rule = std::string_view(storage);
    auto line = [&] {
        const auto end = rule.find('\n');
        auto value = rule.substr(0, end);
        rule.remove_prefix(end == rule.npos ? rule.size() : end + 1);
        if (!value.empty() && value.back() == '\r') value.remove_suffix(1);
        return value;
    };
    if (line() != "detail_motion") return {};
    auto matches = [&](std::string_view data) { return !data.empty() && MatchesShaderDigest(data, line()); };
    const auto still = read(DetailStill);
    const auto wave = read(DetailWave);
    const auto pixel = read("deffer_base_aref_flat.ps");
    if (entry != (file == DetailStill ? still : file == DetailWave ? wave : pixel) ||
        !matches(still) || !matches(wave) || !matches(pixel))
        return {};
    for (const char* path : {"common_iostructs.h", "screenspace_mvectors.h", "gbuffer_stage.h"})
        if (!matches(read(path))) return {};
    if (!rule.empty()) return {};

    auto stationary = DetailPositions(still, false);
    auto moving = DetailPositions(wave, true);
    if (stationary.empty() || moving.empty()) return {};
    if (file == DetailStill) return stationary;
    if (file == DetailWave) return moving;
    return pixel;
}
}
