#pragma once

#include <initializer_list>
#include <string>
#include <string_view>

namespace dx12
{
inline bool MatchesShaderDigest(std::string_view source, std::string_view digest);
inline std::string AdaptCanopy(std::string_view source);

// Only static geometry uses the zero marker. Model and HUD shaders carry
// independent data in the same channel and must keep their original output.
inline bool StaticSurfaceFile(std::string_view file)
{
    if (file == "deffer_impl_flat.vs" || file == "deffer_impl_flat_d.vs") return true;
    for (std::string_view stem : {"deffer_base_bump", "deffer_base_lmh_bump"})
    {
        if (file.substr(0, stem.size()) != stem) continue;
        const auto suffix = file.substr(stem.size());
        return suffix == ".vs" || suffix == "-hq.vs" || suffix == "_d.vs" || suffix == "_d-hq.vs";
    }
    return false;
}

// Blender_tree uses base pixels for opaque trees. Branch/alpha variants
// have separate consumers. Only the listed archive wrappers reach these leaves.
inline const char* TreeSurfacePixel(std::string_view file)
{
    if (file == "deffer_tree_flat.vs" || file == "deffer_tree_flat_d.vs" ||
        file == "deffer_tree_s_flat.vs" || file == "deffer_tree_s_flat_d.vs")
        return "deffer_base_flat.ps";
    if (file == "deffer_tree_bump.vs" || file == "deffer_tree_bump-hq.vs" ||
        file == "deffer_tree_bump_d-hq.vs" || file == "deffer_tree_s_bump.vs" ||
        file == "deffer_tree_s_bump-hq.vs" || file == "deffer_tree_s_bump_d-hq.vs")
        return "deffer_base_bump.ps";
    return nullptr;
}

// A wrapper rule pins its digest and names its final include. Preserve all
// leading defines in order. The base rule pins the VS, layout and winter PS.
// Returning empty keeps the normal package and source selection intact.
template<class Read>
std::string AdaptSurfacePayload(std::string file, std::string_view source, std::string_view rule,
    Read read, const char* treePixel = nullptr)
{
    std::string prefix, storage, nextRule;
    constexpr std::string_view tag = "surface1 ";
    constexpr size_t digestSize = 64;
    const auto allowed = [treePixel](std::string_view name) {
        if (!treePixel) return StaticSurfaceFile(name);
        const auto pixel = TreeSurfacePixel(name);
        return pixel && std::string_view(pixel) == treePixel;
    };
    for (unsigned depth = 0; depth <= 3; ++depth)
    {
        while (!rule.empty() && (rule.back() == '\r' || rule.back() == '\n')) rule.remove_suffix(1);
        if (!allowed(file) || source.empty() || rule.substr(0, tag.size()) != tag) return {};
        rule.remove_prefix(tag.size());
        if (rule.find(' ') != digestSize || !MatchesShaderDigest(source, rule.substr(0, digestSize)))
            return {};
        const auto tail = rule.substr(digestSize + 1);
        if (tail.find(' ') == digestSize)
        {
            if (!treePixel && file != "deffer_base_bump.vs") return {};
            const auto matches = [&](const char* path, std::string_view digest) {
                const auto data = read(path);
                return !data.empty() && MatchesShaderDigest(data, digest);
            };
            if (!matches(treePixel ? treePixel : "deffer_base_bump.ps", tail.substr(digestSize + 1)) ||
                !matches("common_iostructs.h", tail.substr(0, digestSize)))
                return {};
            const bool lower = file == "deffer_tree_flat.vs";
            const std::string_view marker = lower ? "\treturn o;" : treePixel ? "\treturn O;" : "\treturn\tO;";
            const auto pos = source.find(marker);
            if (pos == source.npos || source.find(marker, pos + marker.size()) != source.npos ||
                source.find(".RDrops") != source.npos)
                return {};
            prefix.append(source.substr(0, pos));
            prefix += lower ? "\to.RDrops = 0;\n" : "\tO.RDrops = 0;\n";
            prefix.append(source.substr(pos));
            return prefix;
        }

        if (depth == 3 || !allowed(tail)) return {};
        file.assign(tail);
        while (!source.empty() && (source.back() == '\r' || source.back() == '\n')) source.remove_suffix(1);
        const auto pos = source.rfind("#include");
        if (pos == source.npos || (pos && source[pos - 1] != '\n')) return {};
        const auto include = source.substr(pos + 8);
        const auto quote = include.find_first_not_of(" \t");
        if (quote == 0 || quote == include.npos || include.substr(quote) != "\"" + file + "\"") return {};
        prefix.append(source.substr(0, pos));
        storage = read(file);
        nextRule = read(file + (treePixel ? ".dx12.surface" : ".dx12"));
        source = storage;
        rule = nextRule;
    }
    return {};
}

// The detail branch wrapper uses trunk motion but its pixel shader still
// samples per-tree colour variation. Preserve that motion and supply only
// the missing component, using the same spatial cell as the other branches.
inline constexpr char BranchVertex[] = "deffer_tree_branch_bump_d-hq.vs";
inline constexpr char BranchPixel[] = "deffer_tree_branch_aref_bump_db-hq.ps";
inline constexpr char BranchRule[] = "deffer_tree_branch_bump_d-hq.vs.dx12.surface";

template<class Read>
std::string AdaptBranchVariation(bool vertex, std::string_view entry, Read read)
{
    const auto storage = read(BranchRule);
    auto rule = std::string_view(storage);
    while (!rule.empty() && (rule.back() == '\r' || rule.back() == '\n')) rule.remove_suffix(1);
    if (rule.substr(0, 7) != "branch1") return {};
    rule.remove_prefix(7);
    auto matches = [&](std::string_view data) {
        if (data.empty() || rule.size() < 65 || rule.front() != ' ' ||
            !MatchesShaderDigest(data, rule.substr(1, 64))) return false;
        rule.remove_prefix(65);
        return true;
    };
    const auto vs = read(BranchVertex);
    const auto ps = read(BranchPixel);
    if (entry != (vertex ? vs : ps) || !matches(vs)) return {};
    const auto base = read("deffer_tree_bump.vs");
    if (!matches(base) || !matches(ps) ||
        !matches(read("deffer_tree_branch_aref_bump-hq.ps")) ||
        !matches(read("common_iostructs.h")) || !rule.empty()) return {};

    auto source = std::string_view(vs);
    while (!source.empty() && (source.back() == '\r' || source.back() == '\n')) source.remove_suffix(1);
    constexpr std::string_view include = "#include \"deffer_tree_bump.vs\"";
    const auto pos = source.rfind(include);
    const auto ret = base.find("\treturn O;");
    if (pos == source.npos || source.substr(pos) != include || (pos && source[pos - 1] != '\n') ||
        ret == base.npos || base.find(".sss_extra") != base.npos) return {};
    // The verified PS must also bypass packaged bytecode with a different layout.
    if (!vertex) return ps;
    std::string result(source.substr(0, pos));
    // The pinned pixel wrapper defines USE_TDETAIL_BUMP alone. Its input
    // omits tcdbump. Keeping that unused output shifts the velocity and
    // colour registers when USE_R2_STATIC_SUN occupies all of TEXCOORD0.
    result += "#undef USE_TDETAIL\n";
    result += "uniform float4 ssfx_floravariation;\n";
    result.append(base, 0, ret);
    result += R"(
    float2 rl_origin = float2(m_xform[0][3], m_xform[2][3]);
    float2 rl_cell = floor((rl_origin + 10.0 * m_xform[0][0]) * ssfx_floravariation.w);
    O.sss_extra.z = hash12(rl_cell);
)";
    result.append(base, ret);
    return result;
}

// Keep instancing opt-in on exactly the original entry points. An archive
// wrapper does not inherit the included shader's permission to instance.
// On a miss the caller still evaluates the original canopy rule normally.
template<class Read>
std::string AdaptTreeSurface(const std::string& file, std::string_view source,
    std::string_view primary, Read read, bool canopy)
{
    const auto pixel = TreeSurfacePixel(file);
    if (!pixel) return {};
    const auto rule = read(file + ".dx12.surface");
    if (rule.empty()) return {};
    if (!primary.empty() && (primary.substr(0, 8) != "canopy1 " ||
        !MatchesShaderDigest(source, primary.substr(8))))
        return {};
    auto result = AdaptSurfacePayload(file, source, rule, read, pixel);
    if (!result.empty() && canopy && !primary.empty()) return AdaptCanopy(result);
    return result;
}
}
