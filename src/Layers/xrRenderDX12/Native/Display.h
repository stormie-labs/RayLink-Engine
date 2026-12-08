#pragma once
#include "Frames.h"
#include "Texture.h"
#include <dxgi1_4.h>

namespace dx12::native
{
// Single recording thread. Use the same direct queue that drives the chain.
// Release borrowed targets and external views, Detach, ResizeBuffers, then Attach.
class Display final
{
public:
    Display();
    ~Display();
    Display(const Display&) = delete;
    Display& operator=(const Display&) = delete;

    HRESULT Attach(IDXGISwapChain3*, ID3D12Device*, ID3D12CommandQueue*);
    HRESULT Detach();
    HRESULT Begin(D3D12_RESOURCE_STATES initial = D3D12_RESOURCE_STATE_RENDER_TARGET);
    HRESULT End(); // Caller runs provider hooks and Present after successful submission.

    // Borrowed for the current recording only. Track all target barriers via Texture.
    ID3D12GraphicsCommandList* List() const;
    Texture* Target() const;
    D3D12_CPU_DESCRIPTOR_HANDLE Rtv() const;
    // Borrowed while attached for KeepAlive, timing and idle waits.
    // Display owns Begin, Submit and Initialize.
    Frames* FrameQueue() const;

private:
    struct State;
    std::unique_ptr<State> state;
};
}
