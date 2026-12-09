#pragma once

#include <initializer_list>
#include <string>
#include <string_view>

namespace dx12
{
inline bool MatchesShaderDigest(std::string_view source, std::string_view digest);

// Blender_BmmD shares the plain pixel shader between HQ without detail and LQ.
// Both stage requests must validate the same files before changing the layout.
template<class Read, class Exists>
bool MatchesImplPair(bool detail, std::string_view entry, std::string_view source, std::string_view rule,
    Read read, Exists exists)
{
    auto line = [&] {
        const auto end = rule.find('\n');
        auto value = rule.substr(0, end);
        rule.remove_prefix(end == rule.npos ? rule.size() : end + 1);
        if (!value.empty() && value.back() == '\r') value.remove_suffix(1);
        return value;
    };
    if (line() != "impl_motion" || exists("deffer_terrain_high_flat_d.ps")) return false;
    if (!detail && exists("deffer_base_flat.vs.dx12")) return false;
    auto matches = [&](const char* path) {
        const auto data = read(path);
        return !data.empty() && (entry != path || source == data) && MatchesShaderDigest(data, line());
    };
    if (detail && !matches("deffer_impl_flat_d.ps")) return false;
    if (!matches("deffer_impl_flat.ps")) return false;
    // Both shipped wrappers also have a compatible static surface rule.
    // Any other explicit rule owns this vertex entry, including an empty one.
    const auto primary = detail ? "deffer_impl_flat_d.vs.dx12" : "deffer_impl_flat.vs.dx12";
    if (exists(primary))
    {
        auto text = read(primary);
        while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
        if (text != "surface1 " + std::string(rule.substr(0, 64)) + " deffer_base_bump.vs") return false;
    }
    if (!matches(detail ? "deffer_impl_flat_d.vs" : "deffer_impl_flat.vs") ||
        !matches(detail ? "deffer_base_bump.vs" : "deffer_base_flat.vs")) return false;
    for (const char* file : {"common.h", "common_iostructs.h", "gbuffer_stage.h", "screenspace_mvectors.h"})
        if (!matches(file)) return false;
    return rule.empty();
}

template<class Read, class Exists>
std::string AdaptImplVertex(std::string_view file, std::string_view source, Read read, Exists exists)
{
    const bool detail = file == "deffer_impl_flat_d.vs";
    if (!detail && file != "deffer_impl_flat.vs" && file != "deffer_base_flat.vs") return {};
    const auto rule = read(detail ? "deffer_impl_flat_d.ps.dx12" : "deffer_impl_flat.ps.dx12");
    if (!MatchesImplPair(detail, file, source, rule, read, exists)) return {};
    // Recompile the pinned source even when its layout already matches.
    // Older packaged bytecode may lack the motion outputs.
    if (file != "deffer_impl_flat.vs") return std::string(source);
    // The archive HQ wrapper emits a bumped layout even without detail.
    // Use the same flat normal and velocity slots as the LQ vertex shader.
    return "#include \"deffer_base_flat.vs\"\n";
}

template<class Read, class Exists>
std::string AdaptImplMotion(std::string_view file, std::string_view source, std::string_view rule, Read read, Exists exists)
{
    const bool detail = file == "deffer_impl_flat_d.ps.dx12";
    if (!detail && file != "deffer_impl_flat.ps.dx12") return {};
    if (!MatchesImplPair(detail, detail ? "deffer_impl_flat_d.ps" : "deffer_impl_flat.ps", source, rule, read, exists)) return {};
    // D3DCompile lacks __has_include. The pinned G-buffer already includes
    // the motion helper, so enable the pack's own velocity assignment.
    return "#define HAS_SSFX_MVECTORS\n" + std::string(source);
}
}
