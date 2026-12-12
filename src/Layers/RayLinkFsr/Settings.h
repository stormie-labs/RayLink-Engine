#pragma once

namespace RayLinkFsr
{
enum Provider : unsigned { Off = 0, Fsr = 1, Dlss = 2, Xess = 3 };
inline unsigned upscaler = Off, quality = 1, framegen = Off, reflex = 0;
inline float sharpness = 0.2f;
inline int dlssMultiplier = 2;

// Effective values are read-only in the console and never persisted.
inline unsigned upscaleActive = Off, generationActive = Off, reflexActive = 0;
#ifdef RAYLINK_NVIDIA
inline int nvidiaBuild = 1;
#else
inline int nvidiaBuild = 0;
#endif
// Last completed temporal GPU interval and most recent CPU wait, in microseconds.
inline int temporalGpuUs = 0, temporalWaitUs = 0, proxyWaitUs = 0;
inline int dlssAvailable = 0, dlssFgMax = 0, reflexAvailable = 0;
inline int xessAvailable = 0, xessFgAvailable = 0;

inline unsigned RequestedGeneration()
{
    return upscaler == Off || upscaler == framegen ? framegen : Off;
}

#ifdef RAYLINK_FSR_CONSOLE
inline xr_token upscalers[] = {{"off", Off}, {"fsr", Fsr}, {"dlss", Dlss}, {"xess", Xess}, {nullptr, 0}};
inline xr_token generators[] = {{"off", Off}, {"fsr", Fsr}, {"dlss", Dlss}, {"xess", Xess}, {nullptr, 0}};
inline xr_token reflexModes[] = {{"off", 0}, {"on", 1}, {"boost", 2}, {nullptr, 0}};
inline xr_token qualities[] = {{"native_aa", 0}, {"quality", 1}, {"balanced", 2},
    {"performance", 3}, {"ultra_performance", 4}, {nullptr, 0}};
#endif
}
