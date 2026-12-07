#pragma once
#include <d3d11.h>
#include <dxgi1_4.h>

struct ID3D12Device;
struct ID3D12CommandQueue;

namespace dx12
{
    // Borrowed pointers. The renderer owns one device and one ordered direct queue.
    ID3D12Device* Device();
    ID3D12CommandQueue* Queue();
    bool Probe();
    HRESULT SelectOutput(IDXGIFactory2* factory, HMONITOR target, IDXGIAdapter1** adapter, IDXGIOutput** output);
    HRESULT Create(IDXGIAdapter1* adapter, UINT flags, ID3D11Device** device,
        ID3D11DeviceContext** context, D3D_FEATURE_LEVEL* level);
    HRESULT CreateSwapChain(IDXGIFactory2* factory, HWND window, DXGI_SWAP_CHAIN_DESC1& desc,
        DXGI_SWAP_CHAIN_FULLSCREEN_DESC& fullscreen, IDXGISwapChain1** chain);
    HRESULT CreateColor(IDXGISwapChain1* chain, ID3D11Texture2D** texture);
    HRESULT Submit(IDXGISwapChain1* chain);
    HRESULT Present(IDXGISwapChain1* chain, UINT interval, UINT flags);
    HRESULT WaitIdle();
    HRESULT BeforeResize(bool keepSceneViews = false);
    HRESULT Shutdown();
}
