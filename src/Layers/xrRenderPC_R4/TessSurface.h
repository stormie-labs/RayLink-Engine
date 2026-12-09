#pragma once

#include "SurfacePayload.h"

namespace dx12
{
// Both stages share the same control points. Only adapt a matched pair, and
// require the static vertex path to supply the channel that models already write.
template<class Read>
std::string AdaptTessSurface(bool hull, std::string_view source, std::string_view rule, Read read)
{
    while (!rule.empty() && (rule.back() == '\r' || rule.back() == '\n')) rule.remove_suffix(1);
    constexpr std::string_view tag = "tess_surface1 ";
    if (rule.substr(0, tag.size()) != tag) return {};
    rule.remove_prefix(tag.size());

    const auto hs = read("dx11\\tess.hs");
    const auto ds = read("dx11\\tess.ds");
    if (hs.empty() || ds.empty() || source != (hull ? hs : ds)) return {};
    auto matches = [&](const std::string& text) {
        const auto split = rule.find(' ');
        if (split != 64 || !MatchesShaderDigest(text, rule.substr(0, split))) return false;
        rule.remove_prefix(split + 1);
        return true;
    };
    if (!matches(hs) || !matches(ds)) return {};

    // The static rule already validates the layout and consumer against
    // the final two digests. Share that check and its producer validation.
    constexpr auto base = "deffer_base_bump.vs";
    const auto vertex = read(base);
    if (vertex.empty()) return {};
    const auto expected = "surface1 " + ShaderDigest(vertex) + " " + std::string(rule);
    auto actual = read("deffer_base_bump.vs.dx12");
    while (!actual.empty() && (actual.back() == '\r' || actual.back() == '\n')) actual.pop_back();
    if (actual != expected || AdaptSurfacePayload(base, vertex, actual, read).empty()) return {};

    constexpr std::string_view control = "ouput.tcdh\t= ip[i].tcdh;";
    constexpr std::string_view domain = "output.tcdh\t    = bp[0].tcdh*w + bp[1].tcdh*v + bp[2].tcdh*u;";
    const auto h = hs.find(control);
    const auto d = ds.find(domain);
    if (h == hs.npos || d == ds.npos || hs.find(control, h + 1) != hs.npos || ds.find(domain, d + 1) != ds.npos)
        return {};

    // Use the same corrected barycentric coordinates as the material UVs.
    std::string result(source);
    if (hull)
        result.insert(h + control.size(), "\n\touput.RDrops = ip[i].RDrops;");
    else
        result.insert(d + domain.size(), "\n\toutput.RDrops = bp[0].RDrops*w + bp[1].RDrops*v + bp[2].RDrops*u;");
    return result;
}
}
