#pragma once

#include "Fsr.h"

namespace RayLinkXe::Generation
{
bool Available(ID3D12Device*);
HRESULT CreateSwapChain(IDXGIFactory2*, HWND, const DXGI_SWAP_CHAIN_DESC1&,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, ID3D12CommandQueue*, IDXGISwapChain4**);
bool UsesQueue(ID3D12CommandQueue*);
bool Tag(const RayLinkFsr::NativeFrame&);
HRESULT Suspend();
HRESULT Shutdown();

void SimulationStart();
void SimulationEnd();
void RenderStart();
HRESULT PresentStart(UINT flags);
unsigned PresentEnd(HRESULT, UINT flags);
}
