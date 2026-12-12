#pragma once

#include "device_output_hdr.h"
#include "device_output_mode.h"
#ifdef RAYLINK_DX12
#include "../../xrRenderDX12/FrameLatency.h"
#endif

namespace coop_render
{
inline DXGI_FORMAT requested_format(IDXGIOutput* output)
{
    const char* unavailable = ps_r4_hdr10_on ? coop_render::output_pq_reason(output) : nullptr;
    if (unavailable)
        Msg("! HDR10 unavailable (%s), using SDR", unavailable);
    return ps_r4_hdr10_on && !unavailable ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
}

inline void create_chain(CHW& hw)
{
    auto& sd = hw.m_ChainDesc;
    auto& sd_fullscreen = hw.m_ChainDescFullscreen;
    const auto createChain = [&]()
    {
#ifdef RAYLINK_DX12
        return dx12::CreateSwapChain(hw.m_pFactory, hw.m_hWnd, sd, sd_fullscreen, &hw.m_pSwapChain);
#else
        return hw.m_pFactory->CreateSwapChainForHwnd(hw.pDevice, hw.m_hWnd, &sd, &sd_fullscreen, NULL, &hw.m_pSwapChain);
#endif
    };
    HRESULT created = createChain();
    if (FAILED(created) && hdr10_active(hw))
    {
        Msg("! HDR10 swap chain failed (0x%08x), retrying SDR", u32(created));
        sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        if (!sd_fullscreen.Windowed)
            sd_fullscreen.RefreshRate = hw.selectRefresh(sd.Width, sd.Height, sd.Format);
        created = createChain();
    }
#ifdef RAYLINK_DX12
    dx12::RequireStartup(created, "swap chain");
    if (dx12::latency::counters.attached)
        Msg("* DX12 frame latency %u, waited at the frame start", dx12::latency::counters.limit.load());
    else
        Msg("* DX12 frame latency: %s, Present limits the queue",
            dx12::latency::frames ? "the waitable object is unavailable" : "r4_frame_latency 0");
#else
    R_CHK(created);
#endif
}

// Called with no outstanding views, before UpdateViews. Never promote an
// existing SDR chain: its frame-generation proxy and MSAA shaders were
// selected at startup. A display losing PQ can always downgrade on reset.
inline void configure_output(CHW& hw)
{
    Microsoft::WRL::ComPtr<IDXGISwapChain3> chain;
    hw.m_pSwapChain->QueryInterface(IID_PPV_ARGS(chain.GetAddressOf()));
    if (hdr10_active(hw))
    {
        Microsoft::WRL::ComPtr<IDXGIOutput> output;
        hw.m_pSwapChain->GetContainingOutput(output.GetAddressOf());
        const char* reason = ps_r4_hdr10_on ? output_pq_reason(output.Get()) : "disabled";
        if (!reason)
            reason = enable_pq(chain.Get());
        if (!reason)
            return;

        Msg("! HDR10 unavailable (%s), using SDR. Restart to reselect HDR10 and MSAA", reason);
    }
    // The stock Reset resized the buffers with CHK_DX, which a release build skips. A failed SDR selection leaves the
    // descriptor on the buffers the chain still owns and the game runs on; the line in the log is all that is added.
    const HRESULT selected = select_sdr(hw.m_pSwapChain, chain.Get(), hw.m_ChainDesc);
    if (FAILED(selected))
        Msg("! SDR output selection failed (0x%08x)", u32(selected));
}

inline void resize_target(CHW& hw)
{
    auto& cd = hw.m_ChainDesc;
    auto& cd_fs = hw.m_ChainDescFullscreen;
    DXGI_MODE_DESC mode;
    ZeroMemory(&mode, sizeof(mode));

    mode.Width       = cd.Width;
    mode.Height      = cd.Height;
    mode.Format      = cd.Format;
    mode.RefreshRate = cd_fs.RefreshRate;
    HRESULT targetResult = hw.m_pSwapChain->ResizeTarget(&mode);
    if (FAILED(targetResult) && hdr10_active(hw))
    {
        Msg("! HDR10 display mode failed (0x%08x), retrying SDR", u32(targetResult));
        mode.Format = cd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        if (!cd_fs.Windowed)
            mode.RefreshRate = cd_fs.RefreshRate = hw.selectRefresh(cd.Width, cd.Height, cd.Format);
        targetResult = hw.m_pSwapChain->ResizeTarget(&mode);
    }
    if (FAILED(targetResult))
        Msg("! ResizeTarget failed (0x%08x)", u32(targetResult));
}

inline void resize_output(CHW& hw)
{
    auto& cd = hw.m_ChainDesc;
    HRESULT resized = hw.m_pSwapChain->ResizeBuffers(cd.BufferCount, cd.Width, cd.Height, cd.Format, cd.Flags);
    if (FAILED(resized) && hdr10_active(hw))
    {
        Msg("! HDR10 resize failed (0x%08x), retrying SDR", u32(resized));
        cd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        resized = hw.m_pSwapChain->ResizeBuffers(cd.BufferCount, cd.Width, cd.Height, cd.Format, cd.Flags);
    }
    // The stock Reset checked this with CHK_DX, which a release build skips: a failed resize keeps the old buffers and
    // the game runs on. The line in the log is all that is added.
    if (FAILED(resized))
        Msg("! ResizeBuffers failed (0x%08x)", u32(resized));
    configure_output(hw);
}
}
