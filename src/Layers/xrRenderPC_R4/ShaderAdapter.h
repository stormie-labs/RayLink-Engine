#pragma once

#include "CanopyShader.h"
#include "ContactShader.h"
#include "LodMotion.h"
#include "ImplMotion.h"
#include "DetailMotion.h"
#include "SurfacePayload.h"
#include "TessSurface.h"
#include <bcrypt.h>
#include <utility>
#include <string>
#include <string_view>

#pragma comment(lib, "bcrypt.lib")

namespace dx12
{
// Mirror _CreatePS, which appends the sample to the cache name and drops
// parenthesized options when opening the source.
inline std::string PixelRuleName(std::string_view name, int sample)
{
    if (sample >= 0 && sample <= 7 && name.size() >= 2 &&
        name[name.size()-2] == '_' && name.back() == '0' + sample)
        name.remove_suffix(2);
    return std::string(name.substr(0, name.find('('))) + ".ps.dx12";
}

inline std::string ShaderDigest(std::string_view source)
{
    std::string normalized;
    normalized.reserve(source.size());
    for (size_t i = 0; i < source.size(); ++i)
        if (source[i] != '\r' || i + 1 == source.size() || source[i+1] != '\n')
            normalized += source[i];

    BCRYPT_ALG_HANDLE algorithm{};
    BCRYPT_HASH_HANDLE hash{};
    UCHAR bytes[32]{};
    const bool valid = BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0 &&
        BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) == 0 &&
        BCryptHashData(hash, reinterpret_cast<PUCHAR>(normalized.data()), ULONG(normalized.size()), 0) == 0 &&
        BCryptFinishHash(hash, bytes, sizeof(bytes), 0) == 0;
    if (hash) BCryptDestroyHash(hash);
    if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
    if (!valid) return {};
    constexpr char hex[] = "0123456789abcdef";
    std::string digest(64, '0');
    for (size_t i = 0; i < sizeof(bytes); ++i)
    {
        digest[2*i] = hex[bytes[i] >> 4];
        digest[2*i+1] = hex[bytes[i] & 15];
    }
    return digest;
}

inline bool MatchesShaderDigest(std::string_view source, std::string_view digest)
{
    return digest.size() == 64 && ShaderDigest(source) == digest;
}

// Different packs can share the same unused input. Check every entry even
// after a match so a malformed rule never changes the compiled shader.
inline bool MatchesPixelSource(std::string_view source, std::string_view variants)
{
    const auto actual = ShaderDigest(source);
    bool matched = false;
    for (;;)
    {
        const auto comma = variants.find(',');
        const auto digest = variants.substr(0, comma);
        if (digest.size() != 64 || digest.find_first_not_of("0123456789abcdef") != digest.npos)
            return false;
        matched = matched || digest == actual;
        if (comma == variants.npos) return matched;
        variants.remove_prefix(comma + 1);
    }
}

// A rule contains comma-separated LF-normalized SHA-256 values followed by one literal unused
// float4 input declaration. Only its width may change. Empty means no match.
inline std::string AdaptPixelShader(std::string_view source, std::string_view rule)
{
    const auto newline = rule.find('\n');
    if (newline == rule.npos) return {};
    auto digest = rule.substr(0, newline);
    if (!digest.empty() && digest.back() == '\r') digest.remove_suffix(1);
    auto field = rule.substr(newline + 1);
    if (!field.empty() && field.back() == '\n') field.remove_suffix(1);
    if (!field.empty() && field.back() == '\r') field.remove_suffix(1);
    if (field.size() < 9 || field.substr(0, 6) != "float4" || (field[6] != ' ' && field[6] != '\t') ||
        field.back() != ';' || field.find_first_of(";\r\n") != field.size()-1)
        return {};

    const auto start = field.find_first_not_of(" \t", 6);
    const auto end = field.find_first_of(" \t:", start);
    if (end == field.npos || end == start || field.find(':', end) == field.npos) return {};
    const auto name = field.substr(start, end - start);
    const auto pos = source.find(field);
    if (pos == source.npos || source.find(name) != pos + start ||
        source.find(name, pos + end) != source.npos || !MatchesPixelSource(source, digest))
        return {};

    std::string corrected(source);
    corrected[pos + 5] = '3';
    return corrected;
}

// The sidecar pins one source layout. Wind helpers in included files also
// read m_xform, so the entire vertex invocation must see the selected tree.
inline std::string AdaptTreeShader(std::string_view source, std::string_view rule)
{
    if (!rule.empty() && rule.back() == '\n') rule.remove_suffix(1);
    if (!rule.empty() && rule.back() == '\r') rule.remove_suffix(1);
    if (!MatchesShaderDigest(source, rule)) return {};

    std::string shader(source);
    auto replaceOnce = [&](std::string_view from, std::string_view to)
    {
        const auto pos = shader.find(from);
        if (pos == shader.npos || shader.find(from, pos + from.size()) != shader.npos) return false;
        shader.replace(pos, from.size(), to);
        return true;
    };
    if (!replaceOnce("main ( v_shadow_direct_aref I )",
                     "main ( v_shadow_direct_aref I, uint rl_id : SV_InstanceID )") ||
        !replaceOnce("main ( v_shadow_direct I )",
                     "main ( v_shadow_direct I, uint rl_id : SV_InstanceID )") ||
        !replaceOnce("m_xform;", R"(m_xform;
float3x4 rl_base() { return m_xform; }
static float3x4 rl_world;
#define m_xform rl_world
)"))
        return {};

    const auto transform = shader.find("mul(m_xform , I.P)");
    if (transform == shader.npos) return {};
    const auto line = shader.rfind('\n', transform);
    if (line == shader.npos) return {};
    shader.insert(line + 1, R"(
    rl_world = rl_base();
    if (rl_id > 0u && rl_id <= 15u)
    {
        // Keep even speculative loads inside the array for instance zero.
        uint row = 3u * (clamp(rl_id, 1u, 15u) - 1u);
        rl_world = float3x4(rl_tree_rows[row], rl_tree_rows[row+1], rl_tree_rows[row+2]);
    }
)");
    shader.insert(0, "uniform float4 rl_tree_rows[45];\n");
    shader += "\n#undef m_xform\n";
    return shader;
}

// A rule pins the current source. A second line names a sibling included
// at the very end. Keep the wrapper's defines, validating every link before
// using the adapted base. Unknown variants retain the normal compiler path.
template<class Read>
std::string AdaptVertexShader(std::string file, std::string_view source, Read read, bool canopy = CanopyEnabled(),
    const bool* opened = nullptr)
{
    std::string prefix, storage;
    for (unsigned depth = 0; depth <= 2; ++depth)
    {
        const auto rule = read(file + ".dx12");
        auto text = std::string_view(rule);
        while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.remove_suffix(1);
        if (depth == 0 && text.empty() && opened && *opened) return {};
        if (depth == 0 && text.substr(0, 9) == "surface1 ")
            return AdaptSurfacePayload(file, source, text, read);
        if (depth == 0 && (text.empty() || text.substr(0, 8) == "canopy1 "))
        {
            auto result = AdaptTreeSurface(file, source, text, read, canopy);
            if (!result.empty()) return result;
        }
        const auto split = text.find_first_of("\r\n");
        if (split == text.npos)
        {
            if (text.substr(0, 8) == "canopy1 ")
                return canopy && MatchesShaderDigest(source, text.substr(8)) ? AdaptCanopy(source) : std::string{};
            auto result = AdaptTreeShader(source, text);
            if (result.empty()) return {};
            return prefix + result;
        }
        if (depth == 2 || file.find_first_of("/\\") != file.npos || !MatchesShaderDigest(source, text.substr(0, split))) return {};
        text.remove_prefix(split);
        while (!text.empty() && (text.front() == '\n' || text.front() == '\r')) text.remove_prefix(1);
        if (text.size() <= 3 || text.substr(text.size()-3) != ".vs" ||
            text.substr(0, text.size()-3).find_first_not_of(
                "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") != text.npos)
            return {};
        file.assign(text);
        const auto include = "#include \"" + file + "\"";
        const auto pos = source.rfind(include);
        if (pos == source.npos || (pos && source[pos-1] != '\n') || pos + include.size() != source.size())
            return {};
        prefix.append(source.substr(0, pos));
        storage = read(file);
        if (storage.empty()) return {};
        source = storage;
    }
    return {};
}

// Keep the replacement alive until compilation finishes. An explicit rule
// takes priority even when empty, unreadable after opening, or incompatible.
struct ShaderReplacement
{
    std::string source;
    std::string rule;
};

template<class Files>
ShaderReplacement SelectShader(Files& files, const char* base, std::string_view name,
    std::string_view extension, int sample, std::string_view source)
{
    const bool vertex = extension == "vs";
    const bool tess = extension == "hs" || extension == "ds";
    if (!vertex && extension != "ps" && !tess) return {};

    bool opened = false;
    bool surfaceRule = false;
    auto read = [&](const std::string& file) {
        const auto path = base + file;
        auto* input = files.r_open("$game_shaders$", path.c_str());
        if (!input) return std::string{};
        struct Close
        {
            Files& fs;
            decltype(input) reader;
            ~Close() { fs.r_close(reader); }
        } close{files, input};
        opened = true;
        if (file.size() >= 13 && file.compare(file.size()-13, 13, ".dx12.surface") == 0)
            surfaceRule = true;
        const auto size = input->length();
        if (size <= 0) return std::string{};
        return std::string(static_cast<const char*>(input->pointer()), size_t(size));
    };

    if (tess)
    {
        const auto stem = name.substr(0, name.find('('));
        if (stem != "DX11\\tess" && stem != "dx11\\tess") return {};
        const auto rule = read("tess.dx12");
        if (!opened) return {};
        return {AdaptTessSurface(extension == "hs", source, rule, read), "tess.dx12"};
    }

    auto exists = [&](const char* file) {
        const auto path = std::string(base) + file;
        auto* input = files.r_open("$game_shaders$", path.c_str());
        if (!input) return false;
        files.r_close(input);
        return true;
    };
    const auto file = vertex ? std::string(name.substr(0, name.find('('))) + ".vs" : PixelRuleName(name, sample);
    if ((file == DetailStill || file == DetailWave || file == DetailPixelRule) &&
        !exists("deffer_detail_s_flat.vs.dx12") && !exists("deffer_detail_w_flat.vs.dx12") && !exists(DetailPixelRule))
    {
        auto result = AdaptDetailMotion(file, source, read);
        return {std::move(result), opened ? DetailMotionRule : ""};
    }
    constexpr auto branchPSRule = "deffer_tree_branch_aref_bump_db-hq.ps.dx12";
    if ((vertex ? file == BranchVertex : file == branchPSRule) &&
        !exists("deffer_tree_branch_bump_d-hq.vs.dx12") && !exists(branchPSRule))
    {
        auto result = AdaptBranchVariation(vertex, source, read);
        return {std::move(result), surfaceRule ? BranchRule : ""};
    }
    ShaderReplacement replacement;
    if (vertex)
    {
        replacement.source = AdaptVertexShader(file, source, read, CanopyEnabled(), &opened);
        const bool primaryOpened = opened;
        if (file == "deffer_impl_flat.vs" || file == "deffer_impl_flat_d.vs" || file == "deffer_base_flat.vs")
        {
            auto impl = AdaptImplVertex(file, source, read, exists);
            if (!impl.empty() && (file == "deffer_impl_flat.vs" || replacement.source.empty()))
                return {std::move(impl), file == "deffer_impl_flat_d.vs"
                    ? "deffer_impl_flat_d.ps.dx12" : "deffer_impl_flat.ps.dx12"};
            opened = primaryOpened;
        }
        if (!opened && file == "lod.vs")
        {
            // Match both stages together. A packaged vertex blob may predate
            // the motion outputs even when the loose vertex source is current.
            const auto rule = read("lod.ps.dx12");
            auto dependency = [&](const char* path) {
                return std::string_view(path) == "lod.vs" ? std::string(source) : read(path);
            };
            if (!rule.empty() && !AdaptLodMotion(read("lod.ps"), rule, dependency).empty())
                return {std::string(source), "lod.ps.dx12"};
            return {};
        }
    }
    else
    {
        const auto rule = read(file);
        if (file == "lod.ps.dx12" && rule.compare(0, 10, "lod_motion") == 0)
        {
            if (!exists("lod.vs.dx12")) replacement.source = AdaptLodMotion(source, rule, read);
        }
        else if (rule.compare(0, 11, "impl_motion") == 0)
            replacement.source = AdaptImplMotion(file, source, rule, read, exists);
        else
            replacement.source = AdaptPixelShader(source, rule);
        // Keep the original two-line rule readable by older builds. Additional
        // packs may opt into that same declaration by digest only.
        const auto split = rule.find_first_of("\r\n");
        if (replacement.source.empty() && split == 64)
        {
            auto variants = read(file + ".variants");
            if (!variants.empty() && variants.back() == '\n') variants.pop_back();
            if (!variants.empty() && variants.back() == '\r') variants.pop_back();
            if (!variants.empty() && variants.find_first_of("\r\n") == variants.npos)
                replacement.source = AdaptPixelShader(source,
                    rule.substr(0, split) + "," + variants + rule.substr(split));
        }
    }
    const bool explicitRule = opened;
    if (!vertex && !explicitRule && replacement.source.empty())
        replacement.source = AdaptContactShader(file, source, read);
    if (explicitRule || !replacement.source.empty())
        replacement.rule = vertex ? file + (surfaceRule ? ".dx12.surface" : ".dx12") : file;
    return replacement;
}
}
