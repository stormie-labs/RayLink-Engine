#pragma once
#include "../xrRender/FarSun.h"
#include "ContactHistory.h"
#include "FarSunTimings.h"
#include "LocalLightConstants.h"
#include <atomic>

namespace dx12
{
// One render target owns the histories and interned names until device reset.
class LightingState
{
public:
    sun::FarSun farSun;
    LocalLightConstants localConstants;
    ContactHistory contactHistory;
    shared_str treeShadowRows{"rl_tree_rows"};

    // Level loading can run on a worker. Release cached depth only on the render thread.
    void RequestSunReset() { resetFarSun.store(true); }

    void BeginFrame(unsigned frame)
    {
        if (resetFarSun.exchange(false))
        {
            farSun = {};
            SetFarSunTimings(0, 0, 0, 0);
        }
        farSun.expire(frame);
    }

private:
    std::atomic<bool> resetFarSun{false};
};
}
