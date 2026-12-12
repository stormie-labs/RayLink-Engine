#include "Frames.h"
#include "Texture.h"
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <dxgi1_6.h>
#include <iterator>
#include <new>
#include <vector>

namespace dx12::native
{
using Microsoft::WRL::ComPtr;
#define FRAME_TRY(expr) do { const HRESULT result = (expr); if (FAILED(result)) return result; } while (false)

struct Frames::State
{
    static constexpr UINT passCount = UINT(Pass::Count);
    static constexpr UINT queryCount = 2 + 2 * passCount;
    struct Pair
    {
        UINT start{}, end{};
        bool invalid{};
    };
    struct Slot
    {
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> list;
        ComPtr<ID3D12Resource> times;
        std::vector<ComPtr<IUnknown>> retained;
        UINT64 pending = 0;
        Pair passes[passCount]{};
        UINT used = 2;
        UINT64 output{};
        bool finalList{};
        UINT64 ticket{};
        PassObserver observer{};
    };
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12QueryHeap> queries;
    std::vector<Slot> slots;
    Slot* recording = nullptr;
    // A hit is valid only within one recording. Collisions retain another
    // reference in the slot, which remains the sole owner through its fence.
    std::array<IUnknown*, 512> recent{};
    std::vector<std::shared_ptr<detail::TextureStates>> touched;
    std::vector<D3D12_RESOURCE_BARRIER> barriers;
    UINT batches{};
    BarrierCounts counts;

    void FlushBarriers()
    {
        if (barriers.empty()) return;
        if (recording)
        {
            recording->list->ResourceBarrier(UINT(barriers.size()), barriers.data());
            ++counts.calls;
            counts.barriers += barriers.size();
        }
        barriers.clear();
    }

    void FinishTransitions(bool executed) noexcept
    {
        for (const auto& texture : touched)
        {
            if (!executed)
            {
                texture->current.swap(texture->saved);
                texture->uniform = false;
            }
            texture->owner = nullptr;
        }
        touched.clear();
    }

    UINT first = 0;
    HANDLE event = nullptr;
    UINT64 submitted = 0;
    UINT64 serial = 0, frequency = 0;
    double waitMs = 0, totalWaitMs = 0, gpuMs = 0;
    FenceWaitTotals waitTotals;
    HRESULT failure = S_OK;
    UINT64 output = 1, collecting = 0;
    UINT seen = 0;
    PassTimings partial, published;

    void CollectPasses(const Slot& slot, const UINT64* ticks)
    {
        if (collecting != slot.output)
        {
            collecting = slot.output;
            partial = {};
            seen = 0;
        }
        partial.markedUs += gpuMs * 1000.0;
        for (UINT i = 0; i < passCount; ++i)
        {
            const auto& pair = slot.passes[i];
            if (!pair.start && !pair.invalid) continue;
            const UINT bit = 1u << i;
            if ((seen & bit) || pair.invalid || !pair.end || ticks[pair.end] < ticks[pair.start])
                partial.us[i] = -1;
            else
                partial.us[i] = 1000000.0 * double(ticks[pair.end] - ticks[pair.start]) / double(frequency);
            seen |= bit;
        }
        if (slot.finalList)
        {
            partial.submission = slot.pending;
            published = partial;
            if (slot.observer) slot.observer(slot.ticket, published);
        }
    }

    ~State() { if (event) CloseHandle(event); }

    HRESULT Signal()
    {
        if (serial >= UINT64_MAX - 1) return E_FAIL;
        return queue->Signal(fence.Get(), ++serial);
    }

    HRESULT Collect(UINT64 required, FenceWait reason)
    {
        waitMs = 0;
        UINT64 done = fence->GetCompletedValue();
        if (done < required)
        {
            FRAME_TRY(fence->SetEventOnCompletion(required, event));
            const auto start = std::chrono::steady_clock::now();
            const DWORD status = WaitForSingleObject(event, INFINITE);
            if (status != WAIT_OBJECT_0) return HRESULT_FROM_WIN32(GetLastError());
            waitMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - start).count();
            totalWaitMs += waitMs;
            auto& sample = waitTotals.samples[static_cast<UINT>(reason)];
            ++sample.calls;
            sample.milliseconds += waitMs;
            done = fence->GetCompletedValue();
        }
        if (done == UINT64_MAX) return device->GetDeviceRemovedReason();
        if (done < required) return E_FAIL;
        // Slot indices wrap. Fold marked batches in fence order before publishing
        // an output, even when several slots retire in one Collect.
        Slot* ready[DXGI_MAX_SWAP_CHAIN_BUFFERS];
        UINT count = 0;
        for (auto& slot : slots)
            if (slot.pending && slot.pending <= done) ready[count++] = &slot;
        if (count > 1)
            std::sort(ready, ready + count, [](const Slot* a, const Slot* b) { return a->pending < b->pending; });
        for (UINT i = 0; i < count; ++i)
        {
            auto& slot = *ready[i];
            if (slot.output || i + 1 == count)
            {
                void* mapped = nullptr;
                FRAME_TRY(slot.times->Map(0, nullptr, &mapped));
                const auto ticks = static_cast<const UINT64*>(mapped);
                gpuMs = 1000.0 * static_cast<double>(ticks[1] - ticks[0]) / static_cast<double>(frequency);
                if (slot.output) CollectPasses(slot, ticks);
                const D3D12_RANGE written{};
                slot.times->Unmap(0, &written);
            }
            slot.pending = 0;
            slot.retained.clear();
        }
        return S_OK;
    }
};

Frames::Frames() = default;
Frames::~Frames()
{
    if (state)
    {
        state->recording = nullptr;
        state->FinishTransitions(false);
        // A failed queue signal leaves ownership uncertain until removal or a successful drain.
        if (SUCCEEDED(state->device->GetDeviceRemovedReason()))
        {
            HRESULT drain = state->Signal();
            if (SUCCEEDED(drain))
                drain = state->fence->SetEventOnCompletion(state->serial, nullptr);
            if (FAILED(drain) && SUCCEEDED(state->device->GetDeviceRemovedReason()))
                state.release(); // Last resort: never free storage still referenced by a live GPU.
        }
    }
}

HRESULT Frames::Initialize(ID3D12Device* device, ID3D12CommandQueue* queue, UINT count)
try
{
    if (!device || !queue || !count || count > DXGI_MAX_SWAP_CHAIN_BUFFERS ||
        queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) return E_INVALIDARG;
    ComPtr<ID3D12Device> owner;
    FRAME_TRY(queue->GetDevice(IID_PPV_ARGS(&owner)));
    if (owner.Get() != device) return E_INVALIDARG;
    if (state && SUCCEEDED(state->device->GetDeviceRemovedReason())) FRAME_TRY(WaitIdle());
    auto next = std::make_unique<State>();
    next->device = device;
    next->queue = queue;
    next->slots.resize(count);
    next->event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!next->event) return HRESULT_FROM_WIN32(GetLastError());
    FRAME_TRY(queue->GetTimestampFrequency(&next->frequency));
    if (!next->frequency) return E_FAIL;
    FRAME_TRY(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&next->fence)));
    const D3D12_QUERY_HEAP_DESC queries{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, count * State::queryCount, 0};
    FRAME_TRY(device->CreateQueryHeap(&queries, IID_PPV_ARGS(&next->queries)));
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = sizeof(UINT64) * State::queryCount;
    desc.Height = 1;
    desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    for (auto& slot : next->slots)
    {
        FRAME_TRY(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&slot.allocator)));
        FRAME_TRY(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, slot.allocator.Get(),
            nullptr, IID_PPV_ARGS(&slot.list)));
        FRAME_TRY(slot.list->Close());
        FRAME_TRY(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&slot.times)));
    }
    state = std::move(next);
    return S_OK;
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }

HRESULT Frames::Begin(UINT index)
{
    if (!state || state->recording) return E_UNEXPECTED;
    FRAME_TRY(state->failure);
    if (index >= state->slots.size()) return E_INVALIDARG;
    auto& slot = state->slots[index];
    FRAME_TRY(state->Collect(slot.pending, FenceWait::Allocator));
    FRAME_TRY(slot.allocator->Reset());
    FRAME_TRY(slot.list->Reset(slot.allocator.Get(), nullptr));
    state->recent.fill(nullptr);
    state->recording = &slot;
    slot.used = 2;
    slot.output = 0;
    slot.finalList = false;
    slot.observer = nullptr;
    for (auto& pair : slot.passes) pair = {};
    state->first = index * State::queryCount;
    slot.list->EndQuery(state->queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, state->first);
    return S_OK;
}

void Frames::MarkPass(Pass pass, bool begin)
{
    if (!List() || UINT(pass) >= State::passCount) return;
    auto& slot = *state->recording;
    if (slot.finalList) return;
    slot.output = state->output;
    auto& pair = slot.passes[UINT(pass)];
    if (pair.invalid || (begin ? pair.start != 0 : !pair.start || pair.end != 0))
    {
        pair.invalid = true;
        return;
    }
    // Only issued queries occupy the contiguous resolve range.
    UINT& index = begin ? pair.start : pair.end;
    index = slot.used++;
    slot.list->EndQuery(state->queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, state->first + index);
}

void Frames::FinishPasses(UINT64 ticket, PassObserver observer)
{
    if (!List() || state->recording->finalList) return;
    state->recording->output = state->output++;
    state->recording->finalList = true;
    state->recording->ticket = ticket;
    state->recording->observer = observer;
}

PassTimings Frames::LastPasses() const { return state ? state->published : PassTimings{}; }

HRESULT Frames::Submit()
{
    if (!List()) return E_UNEXPECTED;
    state->FlushBarriers();
    state->batches = 0;
    auto& slot = *state->recording;
    state->recording = nullptr;
    slot.list->EndQuery(state->queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, state->first + 1);
    slot.list->ResolveQueryData(state->queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
        state->first, slot.used, slot.times.Get(), 0);
    state->failure = slot.list->Close();
    if (FAILED(state->failure))
    {
        state->FinishTransitions(false);
        slot.retained.clear();
        return state->failure;
    }
    ID3D12CommandList* lists[] = {slot.list.Get()};
    state->queue->ExecuteCommandLists(1, lists);
    // Execution cannot be cancelled if the subsequent queue signal fails.
    state->FinishTransitions(true);
    FRAME_TRY(state->failure = state->Signal());
    state->submitted = slot.pending = state->serial;
    return S_OK;
}

HRESULT Frames::Discard()
{
    if (!List()) return E_UNEXPECTED;
    state->barriers.clear();
    state->batches = 0;
    auto& slot = *state->recording;
    ++state->output; // Abandon any partial sample from previously submitted lists.
    state->recording = nullptr;
    state->failure = slot.list->Close();
    state->FinishTransitions(false);
    slot.retained.clear();
    return state->failure;
}

HRESULT Frames::WaitIdle()
{
    if (!state || state->recording) return E_UNEXPECTED;
    FRAME_TRY(state->Signal());
    return state->Collect(state->serial, FenceWait::Drain);
}

void Frames::Barrier(const D3D12_RESOURCE_BARRIER& barrier)
{
    if (!List()) return;
    auto& waiting = state->barriers;
    if (!state->batches)
    {
        state->recording->list->ResourceBarrier(1, &barrier);
        ++state->counts.calls;
        ++state->counts.barriers;
        return;
    }
    if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && !barrier.Flags)
    {
        const auto& next = barrier.Transition;
        for (auto it = waiting.rbegin(); it != waiting.rend(); ++it)
        {
            if (it->Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || it->Flags ||
                it->Transition.pResource != next.pResource)
                continue;
            auto& last = it->Transition;
            // Only the latest barrier of this resource, and only for the same subresource, can absorb the new one.
            if (last.Subresource != next.Subresource || last.StateAfter != next.StateBefore) break;
            last.StateAfter = next.StateAfter;
            if (last.StateBefore == last.StateAfter) waiting.erase(std::next(it).base());
            return;
        }
    }
    try { waiting.push_back(barrier); }
    catch (const std::bad_alloc&)
    {
        state->FlushBarriers();
        state->recording->list->ResourceBarrier(1, &barrier);
        ++state->counts.calls;
        ++state->counts.barriers;
    }
}

void Frames::OpenBarriers()
{
    if (state) ++state->batches;
}

void Frames::CloseBarriers()
{
    if (!state || !state->batches) return;
    if (!--state->batches) state->FlushBarriers();
}

Frames::BarrierCounts Frames::Barriers() const { return state ? state->counts : BarrierCounts{}; }

ID3D12GraphicsCommandList* Frames::List() const
{
    return state && state->recording ? state->recording->list.Get() : nullptr;
}

HRESULT Frames::Track(const std::shared_ptr<detail::TextureStates>& texture, ID3D12Resource* resource)
try
{
    if (!List()) return E_UNEXPECTED;
    if (texture->owner) return texture->owner == this ? S_OK : E_UNEXPECTED;
    FRAME_TRY(KeepAlive(resource));
    texture->saved = texture->current;
    state->touched.push_back(texture);
    texture->owner = this;
    return S_OK;
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }

HRESULT Frames::KeepAlive(IUnknown* resource)
try
{
    if (!List()) return E_UNEXPECTED;
    if (!resource) return E_INVALIDARG;
    const auto address = reinterpret_cast<std::uintptr_t>(resource);
    auto& recent = state->recent[((address >> 4) ^ (address >> 13)) % state->recent.size()];
    if (recent == resource) return S_OK;
    state->recording->retained.emplace_back(resource);
    recent = resource;
    return S_OK;
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }

double Frames::LastWaitMs() const { return state ? state->waitMs : 0; }
double Frames::TotalWaitMs() const { return state ? state->totalWaitMs : 0; }
FenceWaitTotals Frames::WaitTotals() const { return state ? state->waitTotals : FenceWaitTotals{}; }
double Frames::LastGpuMs() const { return state ? state->gpuMs : 0; }
UINT64 Frames::LastSubmission() const { return state ? state->submitted : 0; }
UINT64 Frames::CompletedSubmission() const
{
    if (!state) return 0;
    const UINT64 value = state->fence->GetCompletedValue();
    return value == UINT64_MAX ? 0 : value;
}

HRESULT Frames::WaitFor(UINT64 value, FenceWait reason)
{
    // Begin retired its slot before opening the list. Collect only visits
    // submitted slots, so a readback can finish without closing this list.
    if (!state) return E_UNEXPECTED;
    if (value > state->submitted || static_cast<UINT>(reason) >= static_cast<UINT>(FenceWait::Count))
        return E_INVALIDARG;
    return state->Collect(value, reason);
}
#undef FRAME_TRY
}
