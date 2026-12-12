#pragma once
#include <dxgi1_5.h>

namespace dx12::native
{
// Owned by the render thread, per swap chain. A generation proxy owns
// its own presentation protocol and must never be driven twice.
class Presentation
{
    bool nativeChain = false;
    bool tearing = false;
public:
    void AttachNative(UINT swapFlags)
    {
        nativeChain = true;
        tearing = (swapFlags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0;
    }

    template<class Flip>
    HRESULT Show(UINT interval, UINT& flags, Flip flip)
    {
        if (!nativeChain || interval || flags != DXGI_PRESENT_ALLOW_TEARING) return flip(flags);
        if (!tearing) flags = 0;
        const HRESULT first = flip(flags);
        // A live display change can invalidate the optional tearing request.
        // Retry only the rejected flip, never the scene submission or a lost device.
        if (first != DXGI_ERROR_INVALID_CALL || !flags) return first;
        flags = 0;
        const HRESULT retry = flip(flags);
        if (SUCCEEDED(retry)) tearing = false;
        return retry;
    }
};
}
