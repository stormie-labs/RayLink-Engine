#pragma once
#ifdef RAYLINK_DX12
#include "../xrRenderDX12/Device.h"
#endif

namespace combine
{
#ifdef RAYLINK_DX12
using Pass = dx12::native::Pass;
using dx12::MarkPass;
#else
enum class Pass { Lighting, Reflections, Atmosphere, Blur, Final, Ambient, Indirect, Water, Antialias, Post };
inline void MarkPass(Pass, bool) {}
#endif

// The outer timer partitions composition. Nested scopes measure individual
// effects without interrupting the enclosing interval.
class Timing
{
    Pass current;

public:
    explicit Timing(Pass pass) : current(pass) { MarkPass(current, true); }
    Timing(const Timing&) = delete;
    Timing& operator=(const Timing&) = delete;
    ~Timing() { MarkPass(current, false); }

    void next(Pass pass)
    {
        MarkPass(current, false);
        current = pass;
        MarkPass(current, true);
    }
};
}
