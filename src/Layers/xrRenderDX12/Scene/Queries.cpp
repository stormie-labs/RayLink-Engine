#include "Queries.h"
#include "Recorder.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <new>

namespace dx12::scene
{
using Microsoft::WRL::ComPtr;
namespace
{
constexpr UINT slotsPerPage = 256;
bool paired(D3D11_QUERY type)
{
    return type == D3D11_QUERY_OCCLUSION || type == D3D11_QUERY_OCCLUSION_PREDICATE ||
        type == D3D11_QUERY_TIMESTAMP_DISJOINT;
}

D3D12_QUERY_TYPE nativeType(D3D11_QUERY type)
{
    if (type == D3D11_QUERY_TIMESTAMP) return D3D12_QUERY_TYPE_TIMESTAMP;
    if (type == D3D11_QUERY_OCCLUSION_PREDICATE) return D3D12_QUERY_TYPE_BINARY_OCCLUSION;
    return D3D12_QUERY_TYPE_OCCLUSION;
}
}

// The renderer preallocates many logical queries. Allocate physical slots on first use,
// sharing a readback buffer instead of committing a resource for each counter.
struct QueryPage
{
    D3D12_QUERY_HEAP_TYPE type{};
    ComPtr<ID3D12QueryHeap> heap;
    ComPtr<ID3D12Resource> results;
    UINT64 retainedGeneration{};
    std::array<std::atomic<bool>, slotsPerPage> used{};

    HRESULT Initialize(ID3D12Device* device, D3D12_QUERY_HEAP_TYPE kind)
    {
        for (auto& slot : used) slot.store(false, std::memory_order_relaxed);
        type = kind;
        const D3D12_QUERY_HEAP_DESC queries{type, slotsPerPage, 0};
        HRESULT hr = device->CreateQueryHeap(&queries, IID_PPV_ARGS(&heap));
        if (FAILED(hr)) return hr;
        D3D12_HEAP_PROPERTIES props{};
        props.Type = D3D12_HEAP_TYPE_READBACK;
        props.CreationNodeMask = props.VisibleNodeMask = 1;
        const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, slotsPerPage * sizeof(UINT64),
            1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        return device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&results));
    }

    bool Reserve(UINT& slot)
    {
        // Allocation belongs to the recording thread. Final Release may run elsewhere.
        for (UINT i = 0; i < slotsPerPage; ++i)
        {
            if (used[i].load(std::memory_order_acquire)) continue;
            used[i].store(true, std::memory_order_relaxed);
            slot = i;
            return true;
        }
        return false;
    }
};

struct QueryPool
{
    std::vector<std::shared_ptr<QueryPage>> pages;
};

Query::Query(const D3D11_QUERY_DESC& value, const std::shared_ptr<QueryPool>& pool) : desc(value), owner(pool) {}

Query::~Query()
{
    // Resolve and subsequent reuse are ordered on one direct queue. Frames retains
    // the physical resources through completion even if the logical query dies.
    if (page) page->used[slot].store(false, std::memory_order_release);
}

UINT Query::GetDataSize() const
{
    switch (desc.Query)
    {
    case D3D11_QUERY_OCCLUSION:
    case D3D11_QUERY_TIMESTAMP: return sizeof(UINT64);
    case D3D11_QUERY_TIMESTAMP_DISJOINT: return sizeof(D3D11_QUERY_DATA_TIMESTAMP_DISJOINT);
    default: return sizeof(BOOL);
    }
}

Queries::Queries(Recorder& owner) : queryRecorder(owner), pool(std::make_shared<QueryPool>()) {}

HRESULT Queries::CreateQuery(const D3D11_QUERY_DESC* desc, Query** out)
{
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!desc || desc->MiscFlags) return E_INVALIDARG;
    if (!paired(desc->Query) && desc->Query != D3D11_QUERY_EVENT && desc->Query != D3D11_QUERY_TIMESTAMP)
        return E_NOTIMPL;
    *out = new (std::nothrow) Query(*desc, pool);
    return *out ? S_OK : E_OUTOFMEMORY;
}

HRESULT Queries::Prepare(Query* q)
try
{
    auto& rec = queryRecorder;
    HRESULT hr = rec.Begin();
    if (FAILED(hr)) return hr;
    if (!rec.pending) rec.pending = std::make_shared<Submission>();
    if (q->desc.Query == D3D11_QUERY_EVENT || q->desc.Query == D3D11_QUERY_TIMESTAMP_DISJOINT) return S_OK;
    if (!q->page)
    {
        const auto kind = q->desc.Query == D3D11_QUERY_TIMESTAMP ?
            D3D12_QUERY_HEAP_TYPE_TIMESTAMP : D3D12_QUERY_HEAP_TYPE_OCCLUSION;
        for (const auto& page : pool->pages)
        {
            if (page->type != kind || !page->Reserve(q->slot)) continue;
            q->page = page;
            break;
        }
        if (!q->page)
        {
            auto page = std::make_shared<QueryPage>();
            hr = page->Initialize(rec.Device(), kind);
            if (FAILED(hr)) return hr;
            pool->pages.push_back(page);
            page->Reserve(q->slot);
            q->page = page;
        }
    }
    if (q->page->retainedGeneration != rec.Generation())
    {
        hr = rec.Frames().KeepAlive(q->page->heap.Get());
        if (FAILED(hr)) return hr;
        hr = rec.Frames().KeepAlive(q->page->results.Get());
        if (FAILED(hr)) return hr;
        q->page->retainedGeneration = rec.Generation();
    }
    return S_OK;
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }

HRESULT Queries::Begin(Query* q)
try
{
    if (!q || q->owner.lock() != pool || !paired(q->desc.Query)) return E_INVALIDARG;
    if (!q->ended && q->submission && q->submission->status == S_FALSE) return E_UNEXPECTED;
    const HRESULT hr = Prepare(q);
    if (FAILED(hr)) return hr;
    auto& rec = queryRecorder;
    auto* heap = q->page ? q->page->heap.Get() : nullptr;
    const auto type = nativeType(q->desc.Query);
    rec.openQueries.push_back({ComPtr<Object>(q), heap, type, q->slot});
    q->submission = rec.pending;
    q->ended = false;
    if (heap) rec.List()->BeginQuery(heap, type, q->slot);
    return S_OK;
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }

HRESULT Queries::End(Query* q)
{
    if (!q || q->owner.lock() != pool) return E_INVALIDARG;
    auto& rec = queryRecorder;
    auto& open = rec.openQueries;
    auto active = open.end();
    if (paired(q->desc.Query))
    {
        active = std::find_if(open.begin(), open.end(), [q](const auto& item) { return item.owner.Get() == q; });
        if (active == open.end()) return E_UNEXPECTED;
    }
    else
    {
        const HRESULT hr = Prepare(q);
        if (FAILED(hr)) return hr;
        q->submission = rec.pending;
    }
    if (q->page)
    {
        auto* heap = q->page->heap.Get();
        const auto type = nativeType(q->desc.Query);
        rec.List()->EndQuery(heap, type, q->slot);
        rec.List()->ResolveQueryData(heap, type, q->slot, 1, q->page->results.Get(), q->slot * sizeof(UINT64));
    }
    q->ended = true;
    if (active != open.end()) open.erase(active);
    return S_OK;
}

HRESULT Queries::GetData(Query* q, void* data, UINT size, UINT flags)
{
    if (!q || q->owner.lock() != pool || size != (data ? q->GetDataSize() : 0) ||
        (flags & ~UINT(D3D11_ASYNC_GETDATA_DONOTFLUSH))) return E_INVALIDARG;
    if (!q->submission) return S_FALSE;
    auto& rec = queryRecorder;
    const auto& batch = *q->submission;
    if (FAILED(batch.status)) return batch.status;
    if (batch.status == S_FALSE)
    {
        if (!q->ended || flags || !rec.openQueries.empty()) return S_FALSE;
        const HRESULT hr = rec.Submit(false);
        if (FAILED(hr)) return hr;
    }
    if (rec.Frames().CompletedSubmission() < batch.fence)
    {
        const HRESULT hr = rec.Device()->GetDeviceRemovedReason();
        return FAILED(hr) ? hr : S_FALSE;
    }
    if (!data) return S_OK;
    if (q->desc.Query == D3D11_QUERY_EVENT)
    {
        const BOOL ready = TRUE;
        std::memcpy(data, &ready, sizeof ready);
    }
    else if (q->desc.Query == D3D11_QUERY_TIMESTAMP_DISJOINT)
    {
        // Both timestamps use the same direct queue clock.
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT info{};
        const HRESULT hr = rec.Queue()->GetTimestampFrequency(&info.Frequency);
        if (FAILED(hr)) return hr;
        std::memcpy(data, &info, sizeof info);
    }
    else
    {
        const SIZE_T offset = q->slot * sizeof(UINT64);
        const D3D12_RANGE read{offset, offset + sizeof(UINT64)}, written{};
        void* mapped = nullptr;
        const HRESULT hr = q->page->results->Map(0, &read, &mapped);
        if (FAILED(hr)) return hr;
        UINT64 value;
        std::memcpy(&value, static_cast<const BYTE*>(mapped) + offset, sizeof value);
        q->page->results->Unmap(0, &written);
        if (q->desc.Query == D3D11_QUERY_OCCLUSION_PREDICATE)
        {
            const BOOL visible = value != 0;
            std::memcpy(data, &visible, sizeof visible);
        }
        else std::memcpy(data, &value, sizeof value);
    }
    return S_OK;
}
}
