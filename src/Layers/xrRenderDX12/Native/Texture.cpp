#include "Texture.h"
#include "Frames.h"
#include <algorithm>
#include <cstring>
#include <new>
#include <utility>

namespace dx12::native
{
using Microsoft::WRL::ComPtr;
namespace
{
HRESULT Count(ID3D12Device* device, const D3D12_RESOURCE_DESC& desc, UINT& count)
{
    if (desc.Dimension < D3D12_RESOURCE_DIMENSION_TEXTURE1D ||
        desc.Dimension > D3D12_RESOURCE_DIMENSION_TEXTURE3D || !desc.MipLevels || !desc.DepthOrArraySize)
        return E_INVALIDARG;
    D3D12_FEATURE_DATA_FORMAT_INFO format{desc.Format, 0};
    HRESULT hr = device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &format, sizeof(format));
    if (FAILED(hr)) return hr;
    const UINT layers = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1u : desc.DepthOrArraySize;
    const UINT64 total = UINT64(layers) * desc.MipLevels * format.PlaneCount;
    if (!total || total > UINT_MAX) return E_INVALIDARG;
    count = static_cast<UINT>(total);
    return S_OK;
}

struct Layout
{
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT placed{};
    UINT rows{};
    UINT64 width{}, bytes{};

    bool Valid() const
    {
        return rows && width && width <= placed.Footprint.RowPitch && placed.Footprint.Depth;
    }

    HRESULT Resolve(ID3D12Device* device, const D3D12_RESOURCE_DESC& desc, UINT index)
    {
        if (desc.SampleDesc.Count != 1) return E_INVALIDARG;
        device->GetCopyableFootprints(&desc, index, 1, 0, &placed, &rows, &width, &bytes);
        return bytes && bytes != UINT64_MAX && bytes <= SIZE_MAX && Valid() ? S_OK : E_INVALIDARG;
    }

    bool ResolvePitches(size_t capacity, size_t& pitch, size_t& slice) const
    {
        const size_t rowBytes = static_cast<size_t>(width);
        const UINT depth = placed.Footprint.Depth;
        if (rows == 1 && (depth == 1 || slice || !pitch))
            pitch = rowBytes;
        if (pitch < rowBytes || capacity < rowBytes ||
            rows - 1 > (capacity - rowBytes) / pitch)
            return false;
        const size_t last = (rows - 1) * pitch + rowBytes;
        if (depth == 1)
        {
            slice = last;
            return true;
        }
        if (!slice)
        {
            if (pitch > SIZE_MAX / rows) return false;
            slice = rows * pitch;
        }
        return slice >= last && depth - 1 <= (capacity - last) / slice;
    }

    void Copy(unsigned char* dst, size_t dstRow, size_t dstSlice,
        const unsigned char* src, size_t srcRow, size_t srcSlice) const
    {
        for (UINT z = 0; z < placed.Footprint.Depth; ++z)
            for (UINT y = 0; y < rows; ++y)
                std::memcpy(dst + z * dstSlice + y * dstRow, src + z * srcSlice + y * srcRow,
                    static_cast<size_t>(width));
    }
};

struct TextureCopy
{
    Layout layout;
    size_t rowPitch{}, slicePitch{};

    void Write(void* mapped, const void* source) const
    {
        auto* dst = static_cast<unsigned char*>(mapped) + layout.placed.Offset;
        const size_t row = layout.placed.Footprint.RowPitch;
        layout.Copy(dst, row, row * layout.rows, static_cast<const unsigned char*>(source), rowPitch, slicePitch);
    }
};

HRESULT StagingBuffer(ID3D12Device* device, UINT64 bytes, bool upload, ID3D12Resource** buffer)
{
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = upload ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_READBACK;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1,
        DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    return device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
        upload ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COPY_DEST,
        nullptr, IID_PPV_ARGS(buffer));
}

void Record(ID3D12GraphicsCommandList* list, ID3D12Resource* texture, UINT index,
    ID3D12Resource* buffer, const Layout& layout, bool upload)
{
    D3D12_TEXTURE_COPY_LOCATION image{}, staging{};
    image.pResource = texture;
    image.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    image.SubresourceIndex = index;
    staging.pResource = buffer;
    staging.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    staging.PlacedFootprint = layout.placed;
    list->CopyTextureRegion(upload ? &image : &staging, 0, 0, 0, upload ? &staging : &image, nullptr);
}
}

HRESULT Texture::Create(ID3D12Device* device, const D3D12_RESOURCE_DESC& desc,
    D3D12_RESOURCE_STATES initial, const D3D12_CLEAR_VALUE* clear)
{
    if (!device) return E_INVALIDARG;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    ComPtr<ID3D12Resource> next;
    HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
        initial, clear, IID_PPV_ARGS(&next));
    return FAILED(hr) ? hr : Attach(next.Get(), initial);
}

HRESULT Texture::Attach(ID3D12Resource* next, D3D12_RESOURCE_STATES initial)
{
    if (!next) return E_INVALIDARG;
    ComPtr<ID3D12Device> device;
    HRESULT hr = next->GetDevice(IID_PPV_ARGS(&device));
    if (FAILED(hr)) return hr;
    UINT count{};
    const auto description = next->GetDesc();
    hr = Count(device.Get(), description, count);
    if (FAILED(hr)) return hr;
    try
    {
        auto nextStates = std::make_shared<detail::TextureStates>();
        nextStates->description = description;
        nextStates->current.assign(count, initial);
        tracked = std::move(nextStates);
    }
    catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
    resource = next;
    return S_OK;
}

HRESULT Texture::Transition(Frames& frames, D3D12_RESOURCE_STATES target, UINT index)
{
    auto* list = frames.List();
    if (!list || !resource) return E_INVALIDARG;
    auto& states = tracked->current;
    constexpr UINT all = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    if (index != all && index >= states.size()) return E_INVALIDARG;
    const HRESULT hr = frames.Track(tracked, Get());
    if (FAILED(hr)) return hr;
    if (index != all && states[index] == target) return S_OK;
    if (index == all && tracked->uniform && states.front() == target) return S_OK;
    // Per-subresource transitions reach the list in one call.
    Frames::Batch batch(frames);
    auto emit = [&](UINT sub, D3D12_RESOURCE_STATES before)
    {
        if (before == target) return;
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {resource.Get(), sub, before, target};
        frames.Barrier(barrier);
    };
    if (index == all && (tracked->uniform ||
        std::all_of(states.begin(), states.end(), [&](auto s){ return s == states.front(); })))
    {
        emit(all, states.front());
        std::fill(states.begin(), states.end(), target);
    }
    else
    {
        const UINT end = index == all ? static_cast<UINT>(states.size()) : index + 1;
        for (UINT i = index == all ? 0 : index; i < end; ++i)
        {
            emit(i, states[i]);
            states[i] = target;
        }
    }
    tracked->uniform = index == all || states.size() == 1;
    return S_OK;
}

HRESULT Texture::Upload(Frames& frames, UINT index, const void* data,
    size_t bytes, size_t pitch, size_t slice, ID3D12Resource** staging)
{
    if (!staging) return E_POINTER;
    *staging = nullptr;
    auto* list = frames.List();
    if (!resource || !list || !data || index >= tracked->current.size()) return E_INVALIDARG;
    ComPtr<ID3D12Device> device;
    HRESULT hr = resource->GetDevice(IID_PPV_ARGS(&device));
    if (FAILED(hr)) return hr;
    TextureCopy copy;
    auto& layout = copy.layout;
    hr = layout.Resolve(device.Get(), Description(), index);
    if (FAILED(hr)) return hr;
    copy.rowPitch = pitch;
    copy.slicePitch = slice;
    if (!layout.ResolvePitches(bytes, copy.rowPitch, copy.slicePitch)) return E_INVALIDARG;
    ComPtr<ID3D12Resource> buffer;
    hr = StagingBuffer(device.Get(), layout.bytes, true, &buffer);
    if (FAILED(hr)) return hr;
    void* mapped{};
    const D3D12_RANGE empty{};
    hr = buffer->Map(0, &empty, &mapped);
    if (FAILED(hr)) return hr;
    copy.Write(mapped, data);
    buffer->Unmap(0, nullptr);
    hr = Transition(frames, D3D12_RESOURCE_STATE_COPY_DEST, index);
    if (FAILED(hr)) return hr;
    hr = frames.KeepAlive(buffer.Get());
    if (FAILED(hr)) return hr;
    Record(list, Get(), index, buffer.Get(), layout, true);
    *staging = buffer.Detach();
    return S_OK;
}

HRESULT Texture::UploadAll(Frames& frames, const TextureUpload* inputs, UINT count)
try
{
    auto* list = frames.List();
    if (!list || !resource || !inputs || !count || count != tracked->current.size() ||
        Description().SampleDesc.Count != 1)
        return E_INVALIDARG;
    if (count == 1)
    {
        const auto& input = inputs[0];
        ComPtr<ID3D12Resource> staging;
        return Upload(frames, 0, input.data, input.bytes, input.rowPitch, input.slicePitch, &staging);
    }

    ComPtr<ID3D12Device> device;
    HRESULT hr = resource->GetDevice(IID_PPV_ARGS(&device));
    if (FAILED(hr)) return hr;
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints(count);
    std::vector<UINT> rows(count);
    std::vector<UINT64> rowBytes(count);
    UINT64 total = 0;
    device->GetCopyableFootprints(&Description(), 0, count, 0, footprints.data(), rows.data(), rowBytes.data(), &total);
    if (!total || total == UINT64_MAX || total > SIZE_MAX) return E_INVALIDARG;

    std::vector<TextureCopy> copies(count);
    for (UINT i = 0; i < count; ++i)
    {
        const auto& input = inputs[i];
        auto& copy = copies[i];
        copy.layout = {footprints[i], rows[i], rowBytes[i], 0};
        copy.rowPitch = input.rowPitch;
        copy.slicePitch = input.slicePitch;
        if (!input.data || !copy.layout.Valid() ||
            !copy.layout.ResolvePitches(input.bytes, copy.rowPitch, copy.slicePitch))
            return E_INVALIDARG;
    }

    ComPtr<ID3D12Resource> staging;
    hr = StagingBuffer(device.Get(), total, true, &staging);
    if (FAILED(hr)) return hr;
    void* mapped{};
    const D3D12_RANGE empty{};
    hr = staging->Map(0, &empty, &mapped);
    if (FAILED(hr)) return hr;
    for (UINT i = 0; i < count; ++i)
        copies[i].Write(mapped, inputs[i].data);
    staging->Unmap(0, nullptr);
    hr = frames.KeepAlive(staging.Get());
    if (FAILED(hr)) return hr;
    hr = Transition(frames, D3D12_RESOURCE_STATE_COPY_DEST);
    if (FAILED(hr)) return hr;
    for (UINT i = 0; i < count; ++i)
        Record(list, Get(), i, staging.Get(), copies[i].layout, true);
    return S_OK;
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }

HRESULT Texture::Readback(Frames& frames, UINT index, ID3D12Resource** staging)
{
    if (!staging) return E_POINTER;
    *staging = nullptr;
    auto* list = frames.List();
    if (!resource || !list || index >= tracked->current.size()) return E_INVALIDARG;
    ComPtr<ID3D12Device> device;
    HRESULT hr = resource->GetDevice(IID_PPV_ARGS(&device));
    if (FAILED(hr)) return hr;
    Layout layout;
    hr = layout.Resolve(device.Get(), Description(), index);
    if (FAILED(hr)) return hr;
    ComPtr<ID3D12Resource> buffer;
    hr = StagingBuffer(device.Get(), layout.bytes, false, &buffer);
    if (FAILED(hr)) return hr;
    hr = Transition(frames, D3D12_RESOURCE_STATE_COPY_SOURCE, index);
    if (FAILED(hr)) return hr;
    hr = frames.KeepAlive(buffer.Get());
    if (FAILED(hr)) return hr;
    Record(list, Get(), index, buffer.Get(), layout, false);
    *staging = buffer.Detach();
    return S_OK;
}

HRESULT Texture::ReadPixels(ID3D12Resource* staging, const D3D12_RESOURCE_DESC& source,
    UINT index, void* data, size_t bytes, size_t pitch, size_t slice)
{
    if (!staging || !data) return E_INVALIDARG;
    ComPtr<ID3D12Device> device;
    HRESULT hr = staging->GetDevice(IID_PPV_ARGS(&device));
    if (FAILED(hr)) return hr;
    UINT count{};
    hr = Count(device.Get(), source, count);
    if (FAILED(hr)) return hr;
    if (index >= count) return E_INVALIDARG;
    Layout layout;
    hr = layout.Resolve(device.Get(), source, index);
    if (FAILED(hr)) return hr;
    const auto desc = staging->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || desc.Width < layout.bytes ||
        !layout.ResolvePitches(bytes, pitch, slice)) return E_INVALIDARG;
    void* mapped{};
    const D3D12_RANGE range{0, static_cast<size_t>(layout.bytes)};
    hr = staging->Map(0, &range, &mapped);
    if (FAILED(hr)) return hr;
    const size_t row = layout.placed.Footprint.RowPitch;
    layout.Copy(static_cast<unsigned char*>(data), pitch, slice,
        static_cast<const unsigned char*>(mapped), row, row * layout.rows);
    const D3D12_RANGE empty{};
    staging->Unmap(0, &empty);
    return S_OK;
}
}
