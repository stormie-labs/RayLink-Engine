#pragma once
#include <cmath>

namespace RayLinkFsr
{
// AMD specifies an absolute mip bias. Keep a sharper user setting without adding it twice.
inline float RecommendedBias(unsigned renderWidth, unsigned displayWidth)
{
    if (!renderWidth || renderWidth >= displayWidth) return 0.f;
    return std::log2(float(renderWidth) / float(displayWidth)) - 1.f;
}

inline float MaterialBias(float configured, float recommended)
{
    return recommended < 0.f && recommended < configured ? recommended : configured;
}
}
