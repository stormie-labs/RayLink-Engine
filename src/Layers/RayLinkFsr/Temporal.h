#pragma once
#include "Fsr.h"
#include <cmath>

namespace RayLinkFsr
{
inline bool CameraCut(const Camera& old, const Camera& current)
{
    if (current.frame != old.frame + 1 || current.alternateView || old.alternateView ||
        current.scopeActive != old.scopeActive || current.scopeOverlay != old.scopeOverlay ||
        current.milliseconds > 250.f || std::abs(current.verticalFov - old.verticalFov) > 0.15f)
        return true;
    float distanceSquared = 0, direction = 0;
    for (unsigned i = 0; i < 3; ++i)
    {
        const float d = current.position[i] - old.position[i];
        distanceSquared += d * d;
        direction += current.forward[i] * old.forward[i];
    }
    return distanceSquared > 25.f || direction < 0.7f;
}
}
