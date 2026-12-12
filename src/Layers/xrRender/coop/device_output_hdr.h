#pragma once

#include <dxgi1_6.h>
#include <wrl/client.h>

namespace coop_render
{
// A successful query alone does not grant presentation, and the driver can
// still reject the switch. Only a null reason commits the renderer to PQ.
template<class Chain>
const char* enable_pq(Chain* chain)
{
    if (!chain)
        return "IDXGISwapChain3 unavailable";
    constexpr auto pq = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
    UINT flags = 0;
    if (FAILED(chain->CheckColorSpaceSupport(pq, &flags)))
        return "PQ support query failed";
    if (!(flags & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT))
        return "PQ presentation unsupported";
    if (FAILED(chain->SetColorSpace1(pq)))
        return "PQ selection failed";
    return nullptr;
}

// Resize before changing the color space. A failed resize must leave the
// descriptor describing the buffers the chain still owns.
template<class Swap, class Chain>
HRESULT select_sdr(Swap* swap, Chain* chain, DXGI_SWAP_CHAIN_DESC1& cd)
{
    constexpr auto sdr = DXGI_FORMAT_R8G8B8A8_UNORM;
    if (cd.Format != sdr)
    {
        const HRESULT hr = swap->ResizeBuffers(cd.BufferCount, cd.Width, cd.Height, sdr, cd.Flags);
        if (FAILED(hr))
            return hr;
        cd.Format = sdr;
    }
    // Older chains have only the default SDR color space.
    return chain ? chain->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709) : S_OK;
}

inline const char* output_pq_reason(IDXGIOutput* output)
{
    Microsoft::WRL::ComPtr<IDXGIOutput6> monitor;
    DXGI_OUTPUT_DESC1 desc{};
    if (!output || FAILED(output->QueryInterface(IID_PPV_ARGS(monitor.GetAddressOf()))) ||
        FAILED(monitor->GetDesc1(&desc)))
        return "display color space unavailable";
    return desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020
        ? nullptr : "display is not in HDR mode";
}
}
