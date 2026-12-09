#pragma once
#include "../Layers/xrRenderDX12/FrameComparison.h"
#include "../Layers/RayLinkFsr/Settings.h"

namespace dx12::compare
{
inline void Abort(const char* reason)
{
    if (!Busy()) return;
    Reset();
    Msg("! [frame-compare] cancelled (%s), normal settings restored", reason);
}

struct Scene
{
    const void* level;
    unsigned width, height, upscale, quality;
    float fov;
    Fvector position, forward, up;

    bool Matches(const Scene& other) const
    {
        return level == other.level && width == other.width && height == other.height &&
            upscale == other.upscale && quality == other.quality && _abs(fov - other.fov) < 0.1f &&
            position.distance_to_sqr(other.position) < 0.0225f &&
            forward.distance_to_sqr(other.forward) < 0.000625f && up.distance_to_sqr(other.up) < 0.000625f;
    }
};

inline void BeginComparison(bool ready)
{
    if (!Busy()) return;
    if (Cancelled()) return Abort("stop");
    if (!ready || !g_pGameLevel || RayLinkFsr::generationActive) return Abort("requires active gameplay without generation");
    if (!run && !Start()) return Abort("start failed");
    presented = 0;
    outputs = 0;
}

inline void EndComparison()
{
    if (!run) return;
    if (Cancelled()) return Abort("stop or resize");
    if (run->pacingChanged) return Abort("window focus or frame cap changed");
    if (outputs != 1 || !presented || RayLinkFsr::generationActive) return Abort("expected one successful real present");
    const Scene current{g_pGameLevel, Device.dwWidth, Device.dwHeight, RayLinkFsr::upscaleActive,
        RayLinkFsr::quality, Device.fFOV, Device.vCameraPosition, Device.vCameraDirection, Device.vCameraTop};
    static Scene initial{};
    static unsigned long long hz = 0;
    if (!run->phase && !run->anchor)
    {
        initial = current;
        LARGE_INTEGER frequency;
        if (!QueryPerformanceFrequency(&frequency) || frequency.QuadPart <= 0) return Abort("clock unavailable");
        hz = static_cast<unsigned long long>(frequency.QuadPart);
    }
    if (!initial.Matches(current)) return Abort("camera, level or settings changed");
    const auto event = run->Sample(presented, hz);
    if (event == Event::Invalid) return Abort("gap, clock or sample count");
    if (event == Event::Continue)
    {
        if (run->measuring && run->Normal()) watching.store(run->feature);
        return;
    }
    watching.store(0);
    if (run->feature != Noise && run->results[run->phase - 1].normal && !observed.exchange(false))
        return Abort("feature was not exercised in a measured B window");
    if (event != Event::Complete) return;
    const auto name = run->feature == Noise ? "noise" : run->feature == Draw ? "draw" : run->feature == Images ? "images" :
        run->feature == Direct ? "constants" : run->feature == Queue ? "queue" : "trees";
    if (run->cap >= 0)
        Msg("* [frame-compare] %s foreground=%d engine_cap=%d", name, int(run->focused), run->cap);
    const auto window = [name](unsigned index, const char* scope, const Result& result)
    {
        Msg("* [frame-compare] %s %u %s %s frames=%u FPS=%.2f low1=%.2f ms50/95/99/99.9=%.3f/%.3f/%.3f/%.3f "
            "over16.7/25/33.3/50=%u/%u/%u/%u", name, index + 1, result.normal ? "B" : "A", scope,
            result.frames, result.fps, result.low, result.ms[0], result.ms[1], result.ms[2], result.ms[3],
            result.over[0], result.over[1], result.over[2], result.over[3]);
    };
    for (unsigned i = 0; i < Run::phases; ++i)
    {
        window(i, "steady", run->results[i]);
        window(i, "including-warmup", run->whole[i]);
    }
    const auto report = [name](const char* metric, Difference delta)
    {
        Msg("* [frame-compare] %s paired B-A %s median=%+.2f range=[%+.2f,%+.2f] positive=%u/%u",
            name, metric, delta.median, delta.least, delta.greatest, delta.improved, Run::phases / 2);
    };
    report("FPS", run->Delta(false));
    report("low1", run->Delta(true));
    Reset();
}
}
