#include "Recorder.h"
#include "../PipelineTimings.h"
#include <dxgi1_4.h>
#include <new>

namespace dx12::scene
{
Recorder::~Recorder()
{
    if (List()) Discard();
}

HRESULT Recorder::Initialize(ID3D12Device* owner, ID3D12CommandQueue* direct, UINT slots, const char* store)
try
{
    if (!owner || !direct || !slots || slots > DXGI_MAX_SWAP_CHAIN_BUFFERS) return E_INVALIDARG;
    if (device) return E_UNEXPECTED;
    auto next = std::make_unique<Slot[]>(slots);
    HRESULT hr = frames.Initialize(owner, direct, slots);
    if (FAILED(hr)) return hr;
    hr = pipelines.Initialize(owner, store);
    if (FAILED(hr)) return hr;
    for (UINT i = 0; i < slots; ++i)
    {
        hr = next[i].first.Initialize(owner);
        if (FAILED(hr)) return hr;
    }
    bindings = std::move(next);
    device = owner;
    queue = direct;
    count = slots;
    return S_OK;
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }

HRESULT Recorder::Begin()
{
    if (!device) return E_UNEXPECTED;
    if (List()) return S_OK;
    const HRESULT hr = frames.Begin(index);
    if (FAILED(hr)) return hr;
    graphics = {};
    auto& slot = bindings[index];
    slot.current = &slot.first;
    slot.used = 0;
    slot.first.Reset();
    ++bindingGeneration;
    // A retained CPU shadow may be rebound after a recorder is recreated.
    // Never mistake another recorder's first batch for an earlier upload.
    static std::atomic<UINT64> nextGeneration{1};
    generation = nextGeneration.fetch_add(1, std::memory_order_relaxed);
    return S_OK;
}

HRESULT Recorder::RotateBindings()
try
{
    if (!List()) return E_UNEXPECTED;
    auto& slot = bindings[index];
    if (slot.used == slot.extra.size())
    {
        pipeline_time::Timer growth{pipeline_time::stats.heaps};
        auto next = std::make_unique<native::Bindings>();
        const HRESULT hr = next->Initialize(Device());
        if (FAILED(hr)) return hr;
        slot.extra.push_back(std::move(next));
    }
    // Begin already waited for this slot. Each pair is selected at most once
    // per list, so earlier draws and their upload addresses remain intact.
    slot.current = slot.extra[slot.used++].get();
    slot.current->Reset();
    ++bindingGeneration;
    return S_OK;
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }

HRESULT Recorder::Submit(bool wait, native::FenceWait reason)
{
    if (!device) return E_UNEXPECTED;
    if (List())
    {
        // A D3D12 query must begin and end on the same command list.
        if (!openQueries.empty()) return E_PENDING;
        const HRESULT hr = frames.Submit();
        if (pending)
        {
            pending->status = hr;
            if (SUCCEEDED(hr)) pending->fence = frames.LastSubmission();
            pending.reset();
        }
        if (FAILED(hr)) return hr;
        index = (index + 1) % count;
    }
    return wait ? frames.WaitFor(frames.LastSubmission(), reason) : S_OK;
}

HRESULT Recorder::Discard()
{
    graphics = {};
    for (const auto& query : openQueries)
        if (query.heap) List()->EndQuery(query.heap, query.type, query.index);
    openQueries.clear();
    if (pending)
    {
        pending->status = E_ABORT;
        pending.reset();
    }
    return frames.Discard();
}
}
