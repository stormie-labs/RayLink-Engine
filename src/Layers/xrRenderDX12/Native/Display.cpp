#include "Display.h"

namespace dx12::native
{
using Microsoft::WRL::ComPtr;
#define DISPLAY_TRY(expr) do { const HRESULT result = (expr); if (FAILED(result)) return result; } while (false)

struct Display::State
{
    ComPtr<ID3D12Device> device;
    ComPtr<IDXGISwapChain3> chain;
    ComPtr<ID3D12DescriptorHeap> heap;
    std::vector<Texture> targets;
    UINT stride = 0;
    UINT index = 0;
    Frames frames; // Drain before releasing targets and descriptors.

    D3D12_CPU_DESCRIPTOR_HANDLE Handle(UINT slot) const
    {
        auto handle = heap->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += SIZE_T(slot) * stride;
        return handle;
    }
};

Display::Display() = default;
Display::~Display() = default;

HRESULT Display::Attach(IDXGISwapChain3* chain, ID3D12Device* device, ID3D12CommandQueue* queue)
try
{
    if (!chain || !device || !queue) return E_INVALIDARG;
    if (state) return E_UNEXPECTED;
    DXGI_SWAP_CHAIN_DESC1 desc{};
    DISPLAY_TRY(chain->GetDesc1(&desc));
    if (!(desc.BufferUsage & DXGI_USAGE_RENDER_TARGET_OUTPUT)) return E_INVALIDARG;
    auto next = std::make_unique<State>();
    next->device = device;
    next->chain = chain;
    DISPLAY_TRY(next->frames.Initialize(device, queue, desc.BufferCount));
    next->targets.resize(desc.BufferCount);
    const D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, desc.BufferCount,
        D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    DISPLAY_TRY(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&next->heap)));
    next->stride = device->GetDescriptorHandleIncrementSize(heap.Type);
    state = std::move(next);
    return S_OK;
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }

HRESULT Display::Detach()
{
    if (!state) return S_OK;
    const HRESULT hr = state->frames.WaitIdle();
    if (SUCCEEDED(hr) || FAILED(state->device->GetDeviceRemovedReason())) state.reset();
    return hr;
}

HRESULT Display::Begin(D3D12_RESOURCE_STATES initial)
{
    if (!state || List()) return E_UNEXPECTED;
    if (initial != D3D12_RESOURCE_STATE_RENDER_TARGET && initial != D3D12_RESOURCE_STATE_COPY_DEST)
        return E_INVALIDARG;
    const UINT index = state->chain->GetCurrentBackBufferIndex();
    // A presentation proxy may replace the resource behind a slot between presents.
    ComPtr<ID3D12Resource> image;
    DISPLAY_TRY(state->chain->GetBuffer(index, IID_PPV_ARGS(&image)));
    auto& frames = state->frames;
    DISPLAY_TRY(frames.Begin(index));
    state->index = index;
    auto& target = *Target();
    HRESULT hr = S_OK;
    if (target.Get() != image.Get())
    {
        hr = target.Attach(image.Get(), D3D12_RESOURCE_STATE_PRESENT);
        if (SUCCEEDED(hr)) state->device->CreateRenderTargetView(image.Get(), nullptr, Rtv());
    }
    if (SUCCEEDED(hr)) hr = frames.KeepAlive(image.Get());
    if (SUCCEEDED(hr)) hr = frames.KeepAlive(state->heap.Get());
    if (SUCCEEDED(hr)) hr = target.Transition(frames, initial);
    if (FAILED(hr))
    {
        DISPLAY_TRY(frames.Discard());
        return hr;
    }
    if (initial == D3D12_RESOURCE_STATE_RENDER_TARGET)
    {
        const auto handle = Rtv();
        List()->OMSetRenderTargets(1, &handle, FALSE, nullptr);
    }
    return S_OK;
}

HRESULT Display::End()
{
    if (!List()) return E_UNEXPECTED;
    const HRESULT hr = Target()->Transition(state->frames, D3D12_RESOURCE_STATE_PRESENT);
    if (FAILED(hr))
    {
        DISPLAY_TRY(state->frames.Discard());
        return hr;
    }
    return state->frames.Submit();
}

ID3D12GraphicsCommandList* Display::List() const
{
    return state ? state->frames.List() : nullptr;
}

Texture* Display::Target() const
{
    return List() ? &state->targets[state->index] : nullptr;
}

D3D12_CPU_DESCRIPTOR_HANDLE Display::Rtv() const
{
    return List() ? state->Handle(state->index) : D3D12_CPU_DESCRIPTOR_HANDLE{};
}

Frames* Display::FrameQueue() const
{
    return state ? &state->frames : nullptr;
}
#undef DISPLAY_TRY
}
