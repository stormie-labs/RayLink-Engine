#pragma once
namespace RayLinkNv
{
constexpr int MaxMultiplier(bool generation, bool reflex, unsigned extra)
{
    return generation && reflex && extra ? (extra >= 5 ? 6 : int(extra) + 1) : 0;
}
constexpr unsigned GeneratedFrames(int requested, int maximum)
{
    if (requested < 2 || maximum < 2) return 0;
    return unsigned((requested < maximum ? requested : maximum) - 1);
}
}
