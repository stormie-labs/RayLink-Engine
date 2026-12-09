#pragma once
#include "../xrRenderDX12/ContactHistory.h"
#include <string>
#include <string_view>

namespace dx12
{
inline bool MatchesShaderDigest(std::string_view source, std::string_view digest);

// Only these entries use the checked motion convention. A changed entry or
// helper keeps the original shader and does not request another depth copy.
template<class Read>
std::string AdaptContactShader(std::string_view file, std::string_view source, Read read)
{
    const bool local = file == "ssfx_sss_ext.ps.dx12";
    if ((!local && file != "ssfx_sss.ps.dx12") || !ContactEnabled()) return {};
    const auto digest = local ?
        "e33caa520dca841e22d48d755e981d481c549852d9ea503a0061f709bef91632" :
        "7ed11f3450fa455964db8496c1adbf23a81aae3f4684692a7b6b9c095840a0ae";
    if (!MatchesShaderDigest(source, digest)) return {};

    struct Input { const char* file; const char* digest; };
    static constexpr Input motionInputs[] = {
        {"screenspace_mvectors.h", "21e68fbf68e1dd06e3d1b562e386017510f4a81d6b42255a4b50ee1909d8ad01"},
        {"deffer_tree_branch_bump-hq.vs", "715615679d86dfd3937fc12140e3fc7ae49df41439132e85e561fb4da75b2fb3"},
        {"deffer_tree_branch_bump_d-hq.vs", "7ab195844d452100c60fdce8758371ae24fd30134bdb13a24e7584f75046d2f5"},
        {"deffer_tree_branch_flat.vs", "6f7157e2aefd1c897bfe1ed1b3135efe312b93e9a3749862dc17cb0b97aa30b3"},
        {"deffer_tree_bump-hq.vs", "206cadb5ea323be3d1af6bf836c35d19013b965d4c5b01ef05e93a37458f8d41"},
        {"deffer_tree_bump.vs", "9eb87d8771eb938840cef6294c5fac05cf986f27f3464f93c3d5cc9dcca7dabf"},
        {"deffer_tree_flat.vs", "bb1d81ec9210fc72c038992939877c912c2c4a236c8a1100789dc4b7633a029d"},
        {"deffer_tree_s_bump.vs", "65f2f1d4455b545c559b2a6d936f6c1fc23500416f630d1a554ac08ff4b26e62"},
        {"deffer_tree_s_flat.vs", "3f2dd2dea3cf5dae8cf6554aa990cd5cf35d79deea1527c033e9b31d21ba589d"},
        {"deffer_tree_branch_aref_flat.ps", "fc75f910364060270fda5932a58c6f4db5b711a6afd1182dc31487672aca0131"},
        {"deffer_tree_branch_aref_bump-hq.ps", "70d21212c5ac1789aacf1f911bff3156e6e118fa5cd9dcf787c40eb7c438dfe7"},
    };
    for (const auto& input : motionInputs)
        if (!MatchesShaderDigest(read(input.file), input.digest)) return {};

    // Insert after motion weighting and the current ray, before any history
    // fetch. The previous clip matrix omits its raster offset. Restore that
    // offset for both textures and the bounds check, preserving noise and HUD.
    const auto pos = source.find("float4 prev_P");
    if (pos == source.npos) return {};
    std::string result(source);
    std::string fix = "if (Motion_Vectors.z <= 0) { if (rl_contact_history.z > 0) return ";
    fix += local ? "sss;" : "float4(sss.r, 0, 1, 0);";
    fix += " Motion_Vectors.xy -= rl_contact_history.xy; }\n";
    result.insert(pos, fix);
    result.insert(0, "uniform float4 rl_contact_history;\n");
    return result;
}
}
