#pragma once

inline bool EnableManualReShade()
{
#ifdef RAYLINK_DX12
    // The addon caches a view and command list from an earlier presentation.
    // Let ReShade process the current swap image at Present, after the HUD.
    return false;
#else
    extern bool init_reshade();
    return init_reshade();
#endif
}
