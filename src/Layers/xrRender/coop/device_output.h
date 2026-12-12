#pragma once

#include "../../../xrCoop/coop_device_rules.h"
#ifdef USE_DX11
#include "device_note_snapshot.h"
#include "device_output_chain.h"
#include "gpu_report.h"
#endif

// Private to dx10HW.cpp.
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

#ifdef RAYLINK_DX12
static DeviceNoteSnapshot<ID3D12Device, IDXGIAdapter3> device_notes;
#else
static DeviceNoteSnapshot<ID3D11Device, IDXGIAdapter3> device_notes;
#endif

static bool renderer_device_lost_note(long /*code*/, char* out, unsigned int out_size)
{
    return device_notes.read(out, out_size);
}

// perf_overlay 2 (coop_perf_overlay.h GpuReport): the pass times (gpu_report.h) and the adapter's video memory.
static bool renderer_gpu_report(bool on, coop::gpu_passes::Report& out)
{
#ifdef RAYLINK_DX12
    if (!on)
        return true;
    frame_report_passes(out);
#else
    if (!pass_timer.ask(on, out))
        return false;
    if (!on)
        return true;
#endif
    device_notes.memory(out.vram_used, out.vram_budget);
    return true;
}

static void install_device_lost_note(r4gpu::Device* device)
{
    Microsoft::WRL::ComPtr<IDXGIAdapter3> memory_adapter;
#ifdef RAYLINK_DX12
    // Keep the native device available for a failed shutdown drain, independent of the scene context.
    if (device && HW.m_pAdapter)
        HW.m_pAdapter->QueryInterface(IID_PPV_ARGS(memory_adapter.GetAddressOf()));
    device_notes.set(device ? dx12::Device() : nullptr, memory_adapter.Get());
#else
    // The device can belong to a different adapter than the selected output.
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgi_device;
    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    if (device && SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(dxgi_device.GetAddressOf()))) &&
        SUCCEEDED(dxgi_device->GetAdapter(adapter.GetAddressOf())))
        adapter.As(&memory_adapter);
    device_notes.set(device, memory_adapter.Get());
#endif
    Debug.set_device_lost_note(renderer_device_lost_note);
    coop_perf_overlay::publish_gpu_report(renderer_gpu_report);
}

static void remove_device_lost_note()
{
    coop_perf_overlay::publish_gpu_report(nullptr);
#ifndef RAYLINK_DX12
    pass_timer.stop();
#endif
    Debug.set_device_lost_note(nullptr);
    device_notes.set(nullptr, nullptr);
}
#endif // USE_DX11

// A 10-bit output can have no listed fullscreen modes. Keep the caller's default
// refresh rate if the list is empty or the display changes between queries.
static xr_vector<DXGI_MODE_DESC> display_modes(IDXGIOutput* output, DXGI_FORMAT format)
{
    UINT count = 0;
    if (!output || FAILED(output->GetDisplayModeList(format, 0, &count, nullptr)) || !count)
        return {};
    xr_vector<DXGI_MODE_DESC> modes;
    modes.resize(count);
    if (FAILED(output->GetDisplayModeList(format, 0, &count, modes.data())))
        return {};
    modes.resize(count);
    return modes;
}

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
