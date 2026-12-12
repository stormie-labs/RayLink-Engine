#include "Transfers.h"
#include <algorithm>
#include <cstring>
#include <new>
#include <utility>

namespace dx12::scene
{
using Microsoft::WRL::ComPtr;
#define RESOURCE_TRY(x) do { const HRESULT hr_ = (x); if (FAILED(hr_)) return hr_; } while (false)

HRESULT detail::AllocateBuffer(ID3D12Device* device, UINT64 bytes, D3D12_HEAP_TYPE type,
    D3D12_RESOURCE_FLAGS flags, ID3D12Resource** out)
{
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = type;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1,
        DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, flags};
    const auto initial = type == D3D12_HEAP_TYPE_UPLOAD ? D3D12_RESOURCE_STATE_GENERIC_READ :
        type == D3D12_HEAP_TYPE_READBACK ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COMMON;
    return device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, initial, nullptr, IID_PPV_ARGS(out));
}

namespace
{
// Allocation metadata only. The draw passes still choose the actual clear color,
// depth and stencil. In particular, distortion can reuse a black target with a different clear.
const D3D12_CLEAR_VALUE* SceneClear(const D3D12_RESOURCE_DESC& d, D3D12_CLEAR_VALUE& clear)
{
    if (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)
    {
        clear.Format = detail::DefaultFormat(d.Format, true);
        clear.DepthStencil = {1.f, 0};
        return &clear;
    }
    if (!(d.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) return nullptr;
    // The scene, bloom, SSAO and fluid passes clear these typed targets to transparent black.
    // Leave other formats (including typeless color with several legal RTVs) to the caller.
    switch (d.Format)
    {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_R8_UNORM:
        clear.Format = d.Format;
        return &clear;
    default:
        return nullptr;
    }
}

bool ValidUsage(D3D11_USAGE usage, UINT bind, UINT access, bool initialized)
{
    switch (usage)
    {
    case D3D11_USAGE_DEFAULT: return !access;
    case D3D11_USAGE_IMMUTABLE: return !access && initialized;
    case D3D11_USAGE_DYNAMIC:
        return access == D3D11_CPU_ACCESS_WRITE &&
            !(bind & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_UNORDERED_ACCESS));
    case D3D11_USAGE_STAGING:
        return !bind && !(access & ~(D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE));
    default: return false;
    }
}

}

HRESULT Buffer::Allocation::Create(ID3D12Device* device, const D3D11_BUFFER_DESC& d)
{
    size = d.ByteWidth;
    constexpr UINT64 alignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
    if (d.BindFlags & D3D11_BIND_CONSTANT_BUFFER) size = (size + alignment - 1) & ~(alignment - 1);
    const auto flags = d.BindFlags & D3D11_BIND_UNORDERED_ACCESS ?
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
    RESOURCE_TRY(detail::AllocateBuffer(device, size, d.Usage == D3D11_USAGE_DYNAMIC ?
        D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_DEFAULT, flags, &storage));
    address = storage->GetGPUVirtualAddress();
    return S_OK;
}

HRESULT Buffer::Transition(Recorder& rec, D3D12_RESOURCE_STATES target)
{
    if (!Native()) return E_INVALIDARG;
    const bool upload = desc.Usage == D3D11_USAGE_DYNAMIC;
    if (upload && (target & ~D3D12_RESOURCE_STATE_GENERIC_READ)) return E_INVALIDARG;
    RESOURCE_TRY(rec.Begin());
    if (batch != rec.Generation())
    {
        RESOURCE_TRY(rec.Frames().KeepAlive(Native()));
        batch = rec.Generation();
        // A discard also starts a new generation without executing its barriers.
        access.Begin(upload);
        if (upload && active.busyUntil != UINT64_MAX)
            active.busyUntil = (std::max)(rec.Frames().LastSubmission(), rec.Frames().CompletedSubmission()) + 1;
    }
    const auto before = access.current;
    if (!upload && access.Change(target))
    {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {Native(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, target};
        rec.Frames().Barrier(barrier);
    }
    return S_OK;
}

HRESULT Buffer::Capture(Buffer** out)
{
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!Native()) return E_INVALIDARG;
    if (desc.Usage != D3D11_USAGE_DYNAMIC)
    {
        AddRef();
        *out = this;
        return S_OK;
    }
    auto* snapshot = new (std::nothrow) Buffer(desc);
    if (!snapshot) return E_OUTOFMEMORY;
    // The replay may cross submissions. Retire this allocation on the next
    // DISCARD instead of recycling it against the original draw's fence.
    active.busyUntil = UINT64_MAX;
    snapshot->active = active;
    *out = snapshot;
    return S_OK;
}

HRESULT Buffer::Rename(Recorder& rec)
try
{
    const UINT64 done = rec.Frames().CompletedSubmission();
    if (active.busyUntil <= done) return S_OK;
    auto available = std::find_if(spare.begin(), spare.end(), [done](const auto& a){ return a.busyUntil <= done; });
    if (available != spare.end())
    {
        std::swap(*available, active);
        if (available->busyUntil == UINT64_MAX) spare.erase(available);
    }
    else
    {
        Allocation next;
        RESOURCE_TRY(next.Create(rec.Device(), desc));
        // Bound retained idle storage after a burst. Frames still owns every in-flight allocation.
        constexpr size_t maxCachedVersions = 8;
        if (active.busyUntil != UINT64_MAX && spare.size() < maxCachedVersions) spare.push_back(std::move(active));
        active = std::move(next);
    }
    batch = 0;
    ++generation;
    return S_OK;
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }

HRESULT Resources::CreateBuffer(const D3D11_BUFFER_DESC* d, const D3D11_SUBRESOURCE_DATA* data, Buffer** out)
{
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!recording.Device() || !d || !d->ByteWidth || (data && !data->pSysMem) ||
        !ValidUsage(d->Usage, d->BindFlags, d->CPUAccessFlags, data != nullptr)) return E_INVALIDARG;
    if ((d->BindFlags & D3D11_BIND_CONSTANT_BUFFER) &&
        (d->ByteWidth % 16 || d->ByteWidth > D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16)) return E_INVALIDARG;
    ComPtr<Buffer> next;
    next.Attach(new (std::nothrow) Buffer(*d));
    if (!next) return E_OUTOFMEMORY;
    RESOURCE_TRY(next->active.Create(recording.Device(), *d));
    if (data && d->Usage == D3D11_USAGE_DYNAMIC)
    {
        void* dst{};
        const D3D12_RANGE empty{};
        RESOURCE_TRY(next->Native()->Map(0, &empty, &dst));
        std::memcpy(dst, data->pSysMem, d->ByteWidth);
        next->Native()->Unmap(0, nullptr);
    }
    else if (data)
        RESOURCE_TRY(InitializeData(next.Get(), data, 1));
    *out = next.Detach();
    return S_OK;
}

void Image::GetDesc(D3D11_TEXTURE1D_DESC* out) const
{
    if (!out) return;
    const auto d = Native()->GetDesc();
    *out = {static_cast<UINT>(d.Width), d.MipLevels, d.DepthOrArraySize, d.Format, usage, bind, access, misc};
}

void Image::GetDesc(D3D11_TEXTURE2D_DESC* out) const
{
    if (!out) return;
    const auto d = Native()->GetDesc();
    *out = {static_cast<UINT>(d.Width), d.Height, d.MipLevels, d.DepthOrArraySize, d.Format, d.SampleDesc,
        usage, bind, access, misc};
}

void Image::GetDesc(D3D11_TEXTURE3D_DESC* out) const
{
    if (!out) return;
    const auto d = Native()->GetDesc();
    *out = {static_cast<UINT>(d.Width), d.Height, d.DepthOrArraySize, d.MipLevels, d.Format, usage, bind, access, misc};
}

HRESULT Resources::Attach(native::Texture&& texture, Image** out)
{
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!texture.Get()) return E_INVALIDARG;
    ComPtr<ID3D12Device> owner;
    RESOURCE_TRY(texture.Get()->GetDevice(IID_PPV_ARGS(&owner)));
    if (owner.Get() != recording.Device()) return E_INVALIDARG;
    const auto d = texture.Get()->GetDesc();
    auto* next = new (std::nothrow) Image(static_cast<D3D11_RESOURCE_DIMENSION>(d.Dimension));
    if (!next) return E_OUTOFMEMORY;
    if (!(d.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) next->bind |= D3D11_BIND_SHADER_RESOURCE;
    if (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) next->bind |= D3D11_BIND_RENDER_TARGET;
    if (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) next->bind |= D3D11_BIND_DEPTH_STENCIL;
    if (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) next->bind |= D3D11_BIND_UNORDERED_ACCESS;
    next->texture = std::move(texture);
    *out = next;
    return S_OK;
}

HRESULT Resources::Attach(ID3D12Resource* raw, D3D12_RESOURCE_STATES initial, Image** out)
{
    if (!out) return E_POINTER;
    *out = nullptr;
    native::Texture texture;
    RESOURCE_TRY(texture.Attach(raw, initial));
    return Attach(std::move(texture), out);
}

HRESULT Resources::Import(native::Dds&& dds, Image** out)
{
    RESOURCE_TRY(Attach(std::move(dds.texture), out));
    (*out)->mapping = dds.srv.Shader4ComponentMapping;
    if (dds.srv.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBE ||
        dds.srv.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY)
        (*out)->misc |= D3D11_RESOURCE_MISC_TEXTURECUBE;
    return S_OK;
}

HRESULT Resources::CreateImage(D3D12_RESOURCE_DIMENSION dim, UINT width, UINT height, UINT layers, UINT mips,
    DXGI_FORMAT format, DXGI_SAMPLE_DESC samples, D3D11_USAGE usage, UINT bind, UINT access, UINT misc,
    const D3D11_SUBRESOURCE_DATA* data, Image** out)
{
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!recording.Device() || !width || !height || !layers || layers > UINT16_MAX || mips > UINT16_MAX ||
        !samples.Count || (samples.Count > 1 && (data || access)) || !ValidUsage(usage, bind, access, data != nullptr))
        return E_INVALIDARG;
    if ((misc & D3D11_RESOURCE_MISC_TEXTURECUBE) &&
        (dim != D3D12_RESOURCE_DIMENSION_TEXTURE2D || width != height || layers % 6)) return E_INVALIDARG;
    D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE;
    if (bind & D3D11_BIND_RENDER_TARGET) flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    if (bind & D3D11_BIND_DEPTH_STENCIL) flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    if (bind & D3D11_BIND_UNORDERED_ACCESS) flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    const D3D12_RESOURCE_DESC d{dim, 0, width, height, static_cast<UINT16>(layers), static_cast<UINT16>(mips),
        format, samples, D3D12_TEXTURE_LAYOUT_UNKNOWN, flags};
    native::Texture texture;
    D3D12_CLEAR_VALUE clear{};
    RESOURCE_TRY(texture.Create(recording.Device(), d, D3D12_RESOURCE_STATE_COMMON, SceneClear(d, clear)));
    ComPtr<Image> next;
    RESOURCE_TRY(Attach(std::move(texture), &next));
    next->usage = usage;
    next->bind = bind;
    next->access = access;
    next->misc = misc;
    if (data)
    {
        const bool volume = dim == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
        const UINT count = next->Native()->GetDesc().MipLevels * (volume ? 1u : layers);
        RESOURCE_TRY(InitializeData(next.Get(), data, count));
    }
    *out = next.Detach();
    return S_OK;
}

HRESULT Resources::CreateTexture1D(const D3D11_TEXTURE1D_DESC* d, const D3D11_SUBRESOURCE_DATA* data, Image** out)
{
    if (!d) { if (out) *out = nullptr; return E_INVALIDARG; }
    return CreateImage(D3D12_RESOURCE_DIMENSION_TEXTURE1D, d->Width, 1, d->ArraySize, d->MipLevels, d->Format,
        {1, 0}, d->Usage, d->BindFlags, d->CPUAccessFlags, d->MiscFlags, data, out);
}

HRESULT Resources::CreateTexture2D(const D3D11_TEXTURE2D_DESC* d, const D3D11_SUBRESOURCE_DATA* data, Image** out)
{
    if (!d) { if (out) *out = nullptr; return E_INVALIDARG; }
    return CreateImage(D3D12_RESOURCE_DIMENSION_TEXTURE2D, d->Width, d->Height, d->ArraySize, d->MipLevels, d->Format,
        d->SampleDesc, d->Usage, d->BindFlags, d->CPUAccessFlags, d->MiscFlags, data, out);
}

HRESULT Resources::CreateTexture3D(const D3D11_TEXTURE3D_DESC* d, const D3D11_SUBRESOURCE_DATA* data, Image** out)
{
    if (!d) { if (out) *out = nullptr; return E_INVALIDARG; }
    return CreateImage(D3D12_RESOURCE_DIMENSION_TEXTURE3D, d->Width, d->Height, d->Depth, d->MipLevels, d->Format,
        {1, 0}, d->Usage, d->BindFlags, d->CPUAccessFlags, d->MiscFlags, data, out);
}
#undef RESOURCE_TRY
}
