#pragma once

#include "../../../xrCoop/coop_device_rules.h"
#ifdef USE_DX11
#include "../../../xrCore/gpu_device_lost.h"
#endif

// Private to dx10HW.cpp. The crash callback reads the live HW device even during teardown.
namespace coop_render
{
#if defined(USE_DX11)
// xr_gpu (xrCore, no Windows headers) spells the codes out; here the SDK's own values check them.
static_assert(xr_gpu::code_ok == S_OK, "xr_gpu::code_ok");
static_assert(xr_gpu::code_invalid_call == DXGI_ERROR_INVALID_CALL, "xr_gpu::code_invalid_call");
static_assert(xr_gpu::code_device_removed == DXGI_ERROR_DEVICE_REMOVED, "xr_gpu::code_device_removed");
static_assert(xr_gpu::code_device_hung == DXGI_ERROR_DEVICE_HUNG, "xr_gpu::code_device_hung");
static_assert(xr_gpu::code_device_reset == DXGI_ERROR_DEVICE_RESET, "xr_gpu::code_device_reset");
static_assert(xr_gpu::code_driver_internal_error == DXGI_ERROR_DRIVER_INTERNAL_ERROR, "xr_gpu::code_driver_internal_error");
static_assert(xr_gpu::code_out_of_memory == E_OUTOFMEMORY, "xr_gpu::code_out_of_memory");

// Report the removal reason in the log and fatal error dialog
// (xrDebug::set_device_lost_note). Set only for the hardware device of CreateDevice, cleared in DestroyDevice before the
// device goes. The adapter is the device's own (the selected output may use another adapter), asked once at
// creation: the crash path only reads it. IDXGIAdapter3 needs Windows 10; without it the note has no memory part.
static IDXGIAdapter3* s_device_lost_adapter = nullptr;

static bool renderer_device_lost_note(long /*code*/, char* out, unsigned int out_size)
{
    auto* const device = HW.pDevice;
    if (!device)
        return false;
    const HRESULT reason = device->GetDeviceRemovedReason();
    DXGI_QUERY_VIDEO_MEMORY_INFO memory = {};
    IDXGIAdapter3* const adapter = s_device_lost_adapter;
    const bool have_memory =
        adapter && SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memory));
    xr_gpu::format_note(out, out_size, reason, have_memory, memory.CurrentUsage, memory.Budget);
    return true;
}

static void install_device_lost_note(r4gpu::Device* device)
{
    _RELEASE(s_device_lost_adapter);
#ifdef RAYLINK_DX12
    if (device && HW.m_pAdapter)
        HW.m_pAdapter->QueryInterface(IID_PPV_ARGS(&s_device_lost_adapter));
#else
    IDXGIDevice* dxgi_device = nullptr;
    if (SUCCEEDED(device->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgi_device)))
    {
        IDXGIAdapter* adapter = nullptr;
        if (SUCCEEDED(dxgi_device->GetAdapter(&adapter)))
        {
            if (FAILED(adapter->QueryInterface(__uuidof(IDXGIAdapter3), (void**)&s_device_lost_adapter)))
                s_device_lost_adapter = nullptr;
            adapter->Release();
        }
        dxgi_device->Release();
    }
#endif
    Debug.set_device_lost_note(renderer_device_lost_note);
}

// Only the hook goes: the adapter stays until the next install (or the process end), so a crash on another thread while
// the device goes cannot reach a released adapter.
static void remove_device_lost_note()
{
    Debug.set_device_lost_note(nullptr);
}
#endif // USE_DX11

// The size of a borderless or fullscreen swap chain: choose_video_mode over the saved vid_mode, the output's own modes
// (modes) and its desktop. A fullscreen size the output does not have takes the desktop and says so once per saved
// size. saved_size is not written: the player's file keeps the size the player chose until the player picks another.
static coop::device::video_mode screen_video_mode(IDXGIOutput* output, u32 screen_mode,
    const u32* saved_size, const xr_token* modes)
{
    const coop::device::video_mode saved{saved_size[0], saved_size[1]};
    xr_vector<coop::device::video_mode> listed;
    for (const xr_token* token = modes; token && token->name; ++token)
    {
        coop::device::video_mode mode{0, 0};
        if (sscanf(token->name, "%ux%u", &mode.width, &mode.height) == 2)
            listed.push_back(mode);
    }
    coop::device::video_mode desktop{0, 0};
    DXGI_OUTPUT_DESC desc;
    if (output && SUCCEEDED(output->GetDesc(&desc)))
    {
        desktop.width = static_cast<unsigned>(desc.DesktopCoordinates.right - desc.DesktopCoordinates.left);
        desktop.height = static_cast<unsigned>(desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top);
    }
    const coop::device::video_mode_choice choice = coop::device::choose_video_mode(static_cast<int>(screen_mode), saved,
        listed.empty() ? nullptr : listed.data(), static_cast<unsigned>(listed.size()), desktop);
    static coop::device::video_mode reported{0, 0};
    if (choice.desktop_instead && (reported.width != saved.width || reported.height != saved.height))
    {
        reported = saved;
        Msg("! [render] vid_mode %ux%u not supported, using the desktop mode %ux%u", saved.width, saved.height,
            choice.mode.width, choice.mode.height);
    }
    return choice.mode;
}

#ifdef USE_DX11
#ifdef RAYLINK_DX12
// Focus changes preserve scene views. Only the presentation images rotate.
static void resize_focus_images(IDXGISwapChain1* chain, const DXGI_SWAP_CHAIN_DESC1& cd)
{
    R_CHK(chain->ResizeBuffers(cd.BufferCount, cd.Width, cd.Height, cd.Format, cd.Flags));
}
#else
// ResizeBuffers refuses while the pipeline still holds a view of the back buffer, and its answer was not read: GetBuffer in
// UpdateViews then ended the game on Alt-Tab (R_CHK, DXGI_ERROR_INVALID_CALL, a fullscreen game on two monitors).
template <class Chain, class Context>
static void resize_back_buffers(Chain* chain, Context* context, const DXGI_SWAP_CHAIN_DESC1& cd, UINT flags)
{
    HRESULT hr = chain->ResizeBuffers(cd.BufferCount, cd.Width, cd.Height, cd.Format, flags);
    for (int i = 0; FAILED(hr) && i < 3; ++i)
    {
        Msg("! ResizeBuffers failed: 0x%08x, the pipeline lets go of the back buffer, try %d", u32(hr), i + 1);
        context->OMSetRenderTargets(0, nullptr, nullptr);
        context->Flush();
        Sleep(100);
        hr = chain->ResizeBuffers(cd.BufferCount, cd.Width, cd.Height, cd.Format, flags);
    }
}
#endif

#endif
} // namespace coop_render
