#include "Bindings.h"
#include <algorithm>
#include <cstring>
#include <new>
#include <utility>

namespace dx12::native
{
HRESULT Bindings::Initialize(ID3D12Device* next)
{
    if (!next) return E_INVALIDARG;
    if (device) return HRESULT_FROM_WIN32(ERROR_ALREADY_INITIALIZED);

    auto create = [next](Heap& heap, D3D12_DESCRIPTOR_HEAP_TYPE type, UINT count)
    {
        const D3D12_DESCRIPTOR_HEAP_DESC desc{type, count, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        heap.capacity = count;
        heap.stride = next->GetDescriptorHandleIncrementSize(type);
        const HRESULT hr = next->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap.storage));
        if (FAILED(hr)) return hr;
        heap.cpu = heap.storage->GetCPUDescriptorHandleForHeapStart();
        heap.gpu = heap.storage->GetGPUDescriptorHandleForHeapStart();
        return hr;
    };
    Heap views, filters;
    HRESULT hr = create(views, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 65536);
    if (FAILED(hr)) return hr;
    hr = create(filters, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 2048);
    if (FAILED(hr)) return hr;
    resources = std::move(views);
    samplers = std::move(filters);
    device = next;
    return S_OK;
}

void Bindings::Reset()
{
    resources.used = samplers.used = 0;
    hotPage = 0;
    for (auto& page : pages) page.used = 0;
}

HRESULT Bindings::Bind(ID3D12GraphicsCommandList* list) const
{
    if (!list || !device) return E_INVALIDARG;
    ID3D12DescriptorHeap* heaps[] = {resources.storage.Get(), samplers.storage.Get()};
    list->SetDescriptorHeaps(2, heaps);
    return S_OK;
}

HRESULT Bindings::Heap::Reserve(UINT count, D3D12_CPU_DESCRIPTOR_HANDLE& start, D3D12_GPU_DESCRIPTOR_HANDLE& table)
{
    if (count > capacity - used) return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    const size_t offset = size_t(used) * stride;
    start.ptr = cpu.ptr + offset;
    table.ptr = gpu.ptr + offset;
    used += count;
    return S_OK;
}

HRESULT Bindings::ConstantTable(const D3D12_CONSTANT_BUFFER_VIEW_DESC* views, UINT count,
    D3D12_GPU_DESCRIPTOR_HANDLE* out)
{
    if (!out) return E_POINTER;
    *out = {};
    if (!device || !views || !count) return E_INVALIDARG;
    D3D12_CPU_DESCRIPTOR_HANDLE dst{};
    const HRESULT hr = resources.Reserve(count, dst, *out);
    if (FAILED(hr)) return hr;
    for (UINT i = 0; i < count; ++i, dst.ptr += resources.stride)
        device->CreateConstantBufferView(views[i].BufferLocation ? &views[i] : nullptr, dst);
    return S_OK;
}

HRESULT Bindings::Table(D3D12_DESCRIPTOR_HEAP_TYPE type, const D3D12_CPU_DESCRIPTOR_HANDLE* sources,
    UINT count, D3D12_GPU_DESCRIPTOR_HANDLE* out)
{
    if (!out) return E_POINTER;
    *out = {};
    if (!device || !sources || !count) return E_INVALIDARG;
    Heap* heap = nullptr;
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) heap = &resources;
    else if (type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) heap = &samplers;
    else return E_INVALIDARG;
    if (count > heap->capacity - heap->used) return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    for (UINT i = 0; i < count; ++i)
        if (!sources[i].ptr) return E_INVALIDARG;

    D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
    const HRESULT hr = heap->Reserve(count, cpu, *out);
    if (FAILED(hr)) return hr;
    // Null source range sizes denote one descriptor per source handle.
    device->CopyDescriptors(1, &cpu, &count, count, sources, nullptr, type);
    return S_OK;
}

HRESULT Bindings::Upload(const void* data, size_t bytes, UINT alignment, D3D12_GPU_VIRTUAL_ADDRESS* address)
{
    if (!address) return E_POINTER;
    *address = 0;
    if (!device || !data || !bytes || !alignment || (alignment & (alignment - 1))) return E_INVALIDARG;
    const size_t mask = alignment - 1;
    if (bytes > SIZE_MAX - mask) return E_INVALIDARG;
    const size_t reserved = alignment == D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT
        ? (bytes + mask) & ~mask : bytes;
    if (reserved > SIZE_MAX - mask) return E_INVALIDARG;

    auto write = [&](Page& page)
    {
        const auto start = page.base + page.used;
        const size_t padding = static_cast<size_t>((0ull - start) & mask);
        const size_t remaining = page.capacity - page.used;
        if (padding > remaining || reserved > remaining - padding) return false;
        auto* dst = page.mapped + page.used + padding;
        std::memcpy(dst, data, bytes);
        if (reserved > bytes) std::memset(dst + bytes, 0, reserved - bytes);
        page.used += padding + reserved;
        *address = start + padding;
        return true;
    };
    if (!pages.empty() && write(pages[hotPage])) return S_OK;
    // A smaller or less aligned upload can still fit an earlier page's tail.
    for (size_t i = 0; i < pages.size(); ++i)
    {
        if (i == hotPage || !write(pages[i])) continue;
        hotPage = i;
        return S_OK;
    }

    Page page;
    page.capacity = (std::max)(size_t{1024 * 1024}, reserved + mask);
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, page.capacity, 1, 1, 1,
        DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&page.storage));
    if (FAILED(hr)) return hr;
    // Persistent upload mapping ends when the resource's final reference is released.
    const D3D12_RANGE noReads{};
    void* mapped{};
    hr = page.storage->Map(0, &noReads, &mapped);
    if (FAILED(hr)) return hr;
    page.base = page.storage->GetGPUVirtualAddress();
    page.mapped = static_cast<unsigned char*>(mapped);
    try { pages.push_back(std::move(page)); }
    catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
    hotPage = pages.size() - 1;
    return write(pages.back()) ? S_OK : E_UNEXPECTED;
}
}
