#pragma once
#include <dxgi1_2.h>
struct ID3D12Device;
struct ID3D12CommandQueue;
namespace RayLinkFsr { struct NativeFrame; }
namespace RayLinkNv
{
    void SetLog(void (*write)(const char*));
    // Called before any swap chain creation. Returns S_FALSE to use ordinary DXGI.
    HRESULT CreateSwapChain(ID3D12Device*, ID3D12CommandQueue*, IDXGIFactory2*, HWND,
        DXGI_SWAP_CHAIN_DESC1&, DXGI_SWAP_CHAIN_FULLSCREEN_DESC&, IDXGISwapChain1**);
    bool InitializeTemporal(unsigned, unsigned, unsigned&, unsigned&, bool&, bool&);
    bool DispatchTemporal(const RayLinkFsr::NativeFrame&);
    bool GenerationActive();
    HRESULT SuspendTemporal();
    HRESULT ReleaseTemporal();
    HRESULT Shutdown();
    void SimulationStart();
    void RenderStart();
    HRESULT PresentStart();
    void PresentEnd();
}
