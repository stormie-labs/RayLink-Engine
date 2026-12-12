#include "Transfers.h"
#include <algorithm>
#include <cstring>
#include <new>

namespace dx12::scene
{
using Microsoft::WRL::ComPtr;
#define COPY_TRY(x) do { const HRESULT hr_ = (x); if (FAILED(hr_)) return hr_; } while (false)
namespace
{
DXGI_FORMAT Family(DXGI_FORMAT f)
{
    struct Group { DXGI_FORMAT first, last; };
    constexpr Group groups[]{
        {DXGI_FORMAT_R32G32B32A32_TYPELESS, DXGI_FORMAT_R32G32B32A32_SINT},
        {DXGI_FORMAT_R32G32B32_TYPELESS, DXGI_FORMAT_R32G32B32_SINT},
        {DXGI_FORMAT_R16G16B16A16_TYPELESS, DXGI_FORMAT_R16G16B16A16_SINT},
        {DXGI_FORMAT_R32G32_TYPELESS, DXGI_FORMAT_R32G32_SINT},
        {DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_X32_TYPELESS_G8X24_UINT},
        {DXGI_FORMAT_R10G10B10A2_TYPELESS, DXGI_FORMAT_R10G10B10A2_UINT},
        {DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_SINT},
        {DXGI_FORMAT_R16G16_TYPELESS, DXGI_FORMAT_R16G16_SINT},
        {DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R32_SINT},
        {DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_X24_TYPELESS_G8_UINT},
        {DXGI_FORMAT_R8G8_TYPELESS, DXGI_FORMAT_R8G8_SINT},
        {DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_SINT},
        {DXGI_FORMAT_R8_TYPELESS, DXGI_FORMAT_R8_SINT},
        {DXGI_FORMAT_BC1_TYPELESS, DXGI_FORMAT_BC1_UNORM_SRGB},
        {DXGI_FORMAT_BC2_TYPELESS, DXGI_FORMAT_BC2_UNORM_SRGB},
        {DXGI_FORMAT_BC3_TYPELESS, DXGI_FORMAT_BC3_UNORM_SRGB},
        {DXGI_FORMAT_BC4_TYPELESS, DXGI_FORMAT_BC4_SNORM},
        {DXGI_FORMAT_BC5_TYPELESS, DXGI_FORMAT_BC5_SNORM},
        {DXGI_FORMAT_BC6H_TYPELESS, DXGI_FORMAT_BC6H_SF16},
        {DXGI_FORMAT_BC7_TYPELESS, DXGI_FORMAT_BC7_UNORM_SRGB}
    };
    if (f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    if (f == DXGI_FORMAT_B8G8R8X8_UNORM || f == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB) return DXGI_FORMAT_B8G8R8X8_TYPELESS;
    for (auto g : groups) if (f >= g.first && f <= g.last) return g.first;
    return f;
}

bool Compatible(const D3D12_RESOURCE_DESC& a, const D3D12_RESOURCE_DESC& b)
{
    return a.Dimension == b.Dimension && a.SampleDesc.Count == b.SampleDesc.Count &&
        a.SampleDesc.Quality == b.SampleDesc.Quality && (a.Format == b.Format || Family(a.Format) == Family(b.Format));
}

struct Region
{
    D3D12_RESOURCE_DESC desc{};
    UINT w{}, h{}, depth{}, block{1};
    bool buffer{};

    bool Init(Resource* resource, UINT sub)
    {
        if (!resource->Native()) return false;
        desc = resource->Native()->GetDesc();
        buffer = desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
        if (buffer)
        {
            D3D11_BUFFER_DESC b{};
            static_cast<Buffer*>(resource)->GetDesc(&b);
            desc.Width = b.ByteWidth;
        }
        const bool volume = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
        if (sub >= desc.MipLevels * (volume ? 1u : UINT(desc.DepthOrArraySize))) return false;
        const UINT level = sub % desc.MipLevels;
        w = (std::max)(1u, static_cast<UINT>(desc.Width >> level));
        h = (std::max)(1u, desc.Height >> level);
        depth = volume ? (std::max)(1u, UINT(desc.DepthOrArraySize) >> level) : 1u;
        const auto f = desc.Format;
        if ((f >= DXGI_FORMAT_BC1_TYPELESS && f <= DXGI_FORMAT_BC5_SNORM) ||
            (f >= DXGI_FORMAT_BC6H_TYPELESS && f <= DXGI_FORMAT_BC7_UNORM_SRGB)) block = 4;
        return true;
    }

    bool Fits(UINT x, UINT y, UINT z, UINT width, UINT height, UINT slices) const
    {
        return width && height && slices && x < w && y < h && z < depth &&
            width <= w - x && height <= h - y && slices <= depth - z &&
            !(x % block || y % block) && (!(width % block) || width == w - x) &&
            (!(height % block) || height == h - y);
    }

    bool Select(const D3D11_BOX* box, D3D12_BOX& part) const
    {
        part = box ? D3D12_BOX{box->left,box->top,box->front,box->right,box->bottom,box->back} :
            D3D12_BOX{0,0,0,w,h,depth};
        return Fits(part.left, part.top, part.front, part.right - part.left, part.bottom - part.top, part.back - part.front);
    }
};

struct Layout
{
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT placed{};
    UINT rows{};
    UINT64 row{}, bytes{};

    HRESULT Get(ID3D12Device* device, const D3D12_RESOURCE_DESC& d, UINT sub)
    {
        if (d.SampleDesc.Count != 1) return E_INVALIDARG;
        D3D12_FEATURE_DATA_FORMAT_INFO info{d.Format, 0};
        COPY_TRY(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &info, sizeof(info)));
        if (info.PlaneCount != 1) return DXGI_ERROR_UNSUPPORTED;
        device->GetCopyableFootprints(&d, sub, 1, 0, &placed, &rows, &row, &bytes);
        return bytes && bytes != UINT64_MAX && rows && row && row <= UINT_MAX / rows ? S_OK : E_INVALIDARG;
    }
};

D3D12_TEXTURE_COPY_LOCATION Location(Resource* r, UINT index)
{
    D3D12_TEXTURE_COPY_LOCATION loc{};
    loc.pResource = r->Native();
    loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    loc.SubresourceIndex = index;
    return loc;
}

HRESULT Transition(Recorder& rec, Resource* r, D3D12_RESOURCE_STATES target, UINT index)
{
    D3D11_RESOURCE_DIMENSION type{};
    r->GetType(&type);
    if (type == D3D11_RESOURCE_DIMENSION_BUFFER) return static_cast<Buffer*>(r)->Transition(rec, target);
    COPY_TRY(rec.Begin());
    return static_cast<Image*>(r)->Surface().Transition(rec.Frames(), target, index);
}

HRESULT ReadBuffer(Recorder& rec, Resource* resource, UINT bytes, ID3D12Resource** out)
{
    ComPtr<ID3D12Resource> temp;
    COPY_TRY(detail::AllocateBuffer(rec.Device(), bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, &temp));
    COPY_TRY(Transition(rec, resource, D3D12_RESOURCE_STATE_COPY_SOURCE, 0));
    COPY_TRY(rec.Frames().KeepAlive(temp.Get()));
    rec.List()->CopyBufferRegion(temp.Get(), 0, resource->Native(), 0, bytes);
    *out = temp.Detach();
    return S_OK;
}
}

HRESULT Resources::CopyResource(Resource* dst, Resource* src)
{
    if (!dst || !src || dst->Native() == src->Native() || dst->map.data.pData || src->map.data.pData) return E_INVALIDARG;
    Region a, b;
    if (!a.Init(dst, 0) || !b.Init(src, 0) || !Compatible(a.desc, b.desc) || a.w != b.w || a.h != b.h ||
        a.desc.DepthOrArraySize != b.desc.DepthOrArraySize || a.desc.MipLevels != b.desc.MipLevels) return E_INVALIDARG;
    constexpr UINT all = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    {
        // Both transitions reach the list in one call before the copy.
        native::Frames::Batch pair(recording.Frames());
        COPY_TRY(Transition(recording, src, D3D12_RESOURCE_STATE_COPY_SOURCE, all));
        COPY_TRY(Transition(recording, dst, D3D12_RESOURCE_STATE_COPY_DEST, all));
    }
    dst->map.pending = 0;
    if (a.buffer) recording.List()->CopyBufferRegion(dst->Native(), 0, src->Native(), 0, a.w);
    else recording.List()->CopyResource(dst->Native(), src->Native());
    return S_OK;
}

HRESULT Resources::CopySubresourceRegion(Resource* dst, UINT dest, UINT x, UINT y, UINT z,
    Resource* src, UINT source, const D3D11_BOX* box)
{
    if (!dst || !src || (dst->Native() == src->Native() && dest == source) ||
        dst->map.data.pData || src->map.data.pData) return E_INVALIDARG;
    Region a, b;
    D3D12_BOX part{};
    if (!a.Init(dst, dest) || !b.Init(src, source) || !Compatible(a.desc, b.desc) || !b.Select(box, part) ||
        !a.Fits(x, y, z, part.right - part.left, part.bottom - part.top, part.back - part.front)) return E_INVALIDARG;
    const bool whole = a.desc.SampleDesc.Count > 1 ||
        ((a.desc.Flags | b.desc.Flags) & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    if (whole && (box || x || y || z || a.w != b.w || a.h != b.h)) return E_INVALIDARG;
    UINT planes = 1;
    if (whole)
    {
        D3D12_FEATURE_DATA_FORMAT_INFO info{a.desc.Format, 0};
        COPY_TRY(recording.Device()->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &info, sizeof(info)));
        planes = info.PlaneCount;
    }
    dst->map.pending = 0;
    for (UINT plane = 0; plane < planes; ++plane)
    {
        const UINT from = source + plane * b.desc.MipLevels * b.desc.DepthOrArraySize;
        const UINT to = dest + plane * a.desc.MipLevels * a.desc.DepthOrArraySize;
        {
            native::Frames::Batch pair(recording.Frames());
            COPY_TRY(Transition(recording, src, D3D12_RESOURCE_STATE_COPY_SOURCE, from));
            COPY_TRY(Transition(recording, dst, D3D12_RESOURCE_STATE_COPY_DEST, to));
        }
        if (a.buffer)
            recording.List()->CopyBufferRegion(dst->Native(), x, src->Native(), part.left, part.right - part.left);
        else
        {
            auto d = Location(dst, to), s = Location(src, from);
            recording.List()->CopyTextureRegion(&d, x, y, z, &s, box ? &part : nullptr);
        }
    }
    return S_OK;
}

HRESULT Resources::ResolveSubresource(Resource* dst, UINT dest, Resource* src, UINT source, DXGI_FORMAT format)
{
    if (!dst || !src || dst->map.data.pData || src->map.data.pData) return E_INVALIDARG;
    Region a, b;
    if (!a.Init(dst, dest) || !b.Init(src, source) || a.desc.SampleDesc.Count != 1 || b.desc.SampleDesc.Count <= 1 ||
        a.desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || a.w != b.w || a.h != b.h ||
        (a.desc.Format != format && a.desc.Format != Family(format)) ||
        (b.desc.Format != format && b.desc.Format != Family(format))) return E_INVALIDARG;
    D3D12_FEATURE_DATA_FORMAT_SUPPORT info{format, {}, {}};
    COPY_TRY(recording.Device()->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &info, sizeof(info)));
    if (!(info.Support1 & D3D12_FORMAT_SUPPORT1_MULTISAMPLE_RESOLVE)) return E_INVALIDARG;
    {
        native::Frames::Batch pair(recording.Frames());
        COPY_TRY(Transition(recording, src, D3D12_RESOURCE_STATE_RESOLVE_SOURCE, source));
        COPY_TRY(Transition(recording, dst, D3D12_RESOURCE_STATE_RESOLVE_DEST, dest));
    }
    dst->map.pending = 0;
    recording.List()->ResolveSubresource(dst->Native(), dest, src->Native(), source, format);
    return S_OK;
}

HRESULT Resources::InitializeData(Resource* dst, const D3D11_SUBRESOURCE_DATA* data, UINT count)
{
    constexpr UINT slots = 8;
    std::lock_guard<std::mutex> guard(uploadMutex);
    if (!uploadsReady)
    {
        COPY_TRY(uploads.Initialize(recording.Device(), recording.Queue(), slots));
        uploadsReady = true;
    }
    COPY_TRY(uploads.Begin(uploadSlot));
    HRESULT hr = S_OK;
    // A new default-heap buffer promotes COMMON to COPY_DEST on first copy
    // and decays back to COMMON at ExecuteCommandLists. Its scene batch stays
    // untouched. Texture::Upload tracks image barriers on the upload list.
    const bool buffer = dst->dimension == D3D11_RESOURCE_DIMENSION_BUFFER;
    if (buffer) hr = uploads.KeepAlive(dst->Native());
    const bool rows = !buffer && dst->dimension != D3D11_RESOURCE_DIMENSION_TEXTURE1D;
    const bool volume = dst->dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D;
    for (UINT i = 0; SUCCEEDED(hr) && i < count; ++i)
        hr = Write(uploads, dst, i, nullptr, data[i].pSysMem,
            rows ? data[i].SysMemPitch : 0, volume ? data[i].SysMemSlicePitch : 0);
    if (FAILED(hr))
    {
        COPY_TRY(uploads.Discard());
        return hr;
    }
    COPY_TRY(uploads.Submit());
    uploadSlot = (uploadSlot + 1) % slots;
    return S_OK;
}

HRESULT Resources::UpdateSubresource(Resource* dst, UINT index, const D3D11_BOX* box,
    const void* data, UINT pitch, UINT slice)
{
    if (!dst || !data || dst->map.data.pData) return E_INVALIDARG;
    if (dst->dimension == D3D11_RESOURCE_DIMENSION_BUFFER)
        COPY_TRY(static_cast<Buffer*>(dst)->Transition(recording, D3D12_RESOURCE_STATE_COPY_DEST));
    else
        COPY_TRY(recording.Begin());
    return Write(recording.Frames(), dst, index, box, data, pitch, slice);
}

HRESULT Resources::Write(native::Frames& frames, Resource* dst, UINT index, const D3D11_BOX* box,
    const void* data, UINT pitch, UINT slice)
{
    if (!dst || !data || dst->map.data.pData) return E_INVALIDARG;
    Region region;
    D3D12_BOX part{};
    if (!region.Init(dst, index) || !region.Select(box, part)) return E_INVALIDARG;
    const UINT width = part.right - part.left, height = part.bottom - part.top, depth = part.back - part.front;
    ComPtr<ID3D12Resource> upload;
    Layout layout;
    size_t row = width, stride = width;
    UINT rows = 1;
    UINT64 bytes = width;
    if (!region.buffer)
    {
        auto d = region.desc;
        UINT sub = index;
        if (box)
        {
            if (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) return E_INVALIDARG;
            d.Width = (width + region.block - 1) / region.block * region.block;
            d.Height = (height + region.block - 1) / region.block * region.block;
            d.DepthOrArraySize = static_cast<UINT16>(depth);
            d.MipLevels = 1;
            d.Alignment = 0;
            sub = 0;
        }
        COPY_TRY(layout.Get(recording.Device(), d, sub));
        row = static_cast<size_t>(layout.row);
        rows = layout.rows;
        bytes = layout.bytes;
        stride = layout.placed.Footprint.RowPitch;
        if (!pitch && rows == 1) pitch = static_cast<UINT>(row);
        if (pitch < row) return E_INVALIDARG;
    }
    else pitch = width;
    const size_t last = size_t(pitch) * (rows - 1) + row;
    const size_t plane = slice ? slice : size_t(pitch) * rows;
    if (depth > 1 && (plane < last || plane > (SIZE_MAX - last) / (depth - 1))) return E_INVALIDARG;
    dst->map.pending = 0;
    if (!region.buffer && !box)
        return static_cast<Image*>(dst)->Surface().Upload(frames, index, data,
            last + plane * (depth - 1), pitch, depth > 1 ? plane : 0, &upload);

    COPY_TRY(detail::AllocateBuffer(recording.Device(), bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, &upload));
    const D3D12_RANGE empty{};
    void* mapped{};
    COPY_TRY(upload->Map(0, &empty, &mapped));
    for (UINT z = 0; z < depth; ++z)
        for (UINT y = 0; y < rows; ++y)
            std::memcpy(static_cast<BYTE*>(mapped) + (size_t(z) * rows + y) * stride,
                static_cast<const BYTE*>(data) + z * plane + size_t(y) * pitch, row);
    upload->Unmap(0, nullptr);
    COPY_TRY(frames.KeepAlive(upload.Get()));
    if (region.buffer)
        frames.List()->CopyBufferRegion(dst->Native(), part.left, upload.Get(), 0, width);
    else
    {
        COPY_TRY(static_cast<Image*>(dst)->Surface().Transition(frames, D3D12_RESOURCE_STATE_COPY_DEST, index));
        auto dest = Location(dst, index);
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = upload.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint = layout.placed;
        const D3D12_BOX source{0,0,0,width,height,depth};
        frames.List()->CopyTextureRegion(&dest, part.left, part.top, part.front, &src, &source);
    }
    return S_OK;
}

HRESULT Resources::Map(Resource* r, UINT index, D3D11_MAP mode, UINT flags, D3D11_MAPPED_SUBRESOURCE* out)
try
{
    if (!out) return E_POINTER;
    *out = {};
    if (!r || r->map.data.pData || (flags & ~D3D11_MAP_FLAG_DO_NOT_WAIT)) return E_INVALIDARG;
    Region region;
    if (!region.Init(r, index)) return E_INVALIDARG;
    auto* buffer = region.buffer ? static_cast<Buffer*>(r) : nullptr;
    auto* image = region.buffer ? nullptr : static_cast<Image*>(r);
    const auto usage = buffer ? buffer->desc.Usage : image->usage;
    const UINT access = buffer ? buffer->desc.CPUAccessFlags : image->access;
    const bool dynamic = usage == D3D11_USAGE_DYNAMIC;
    if (dynamic)
    {
        if (mode != D3D11_MAP_WRITE_DISCARD && !(buffer && mode == D3D11_MAP_WRITE_NO_OVERWRITE)) return E_INVALIDARG;
    }
    else if (usage != D3D11_USAGE_STAGING || mode < D3D11_MAP_READ || mode > D3D11_MAP_READ_WRITE ||
        (mode != D3D11_MAP_WRITE && !(access & D3D11_CPU_ACCESS_READ)) ||
        (mode != D3D11_MAP_READ && !(access & D3D11_CPU_ACCESS_WRITE))) return E_INVALIDARG;

    auto& m = r->map;
    if (buffer && dynamic)
    {
        // The stream appends disjoint ranges for NO_OVERWRITE and discards when the stream wraps.
        if (mode == D3D11_MAP_WRITE_DISCARD) COPY_TRY(buffer->Rename(recording));
        const D3D12_RANGE empty{};
        void* ptr{};
        COPY_TRY(buffer->Native()->Map(0, &empty, &ptr));
        m.data = {ptr, region.w, region.w};
    }
    else
    {
        UINT pitch = region.w, slice = region.w;
        if (image)
        {
            Layout layout;
            COPY_TRY(layout.Get(recording.Device(), region.desc, index));
            pitch = static_cast<UINT>(layout.row);
            slice = pitch * layout.rows;
        }
        // Video and screenshot paths expect tightly packed rows. Keep the
        // aligned D3D12 footprint private and reuse the CPU storage on later maps.
        m.pixels.resize(size_t(slice) * region.depth);
        if (!dynamic)
        {
            // Preserve untouched bytes on staging WRITE as well as READ_WRITE.
            if (!m.pending || m.index != index)
            {
                m.pending = 0;
                m.storage.Reset();
                COPY_TRY(recording.Begin());
                if (buffer) COPY_TRY(ReadBuffer(recording, r, region.w, &m.storage));
                else COPY_TRY(image->Surface().Readback(recording.Frames(), index, &m.storage));
                COPY_TRY(recording.Submit(false));
                m.pending = recording.Frames().LastSubmission();
                m.index = index;
            }
            if (flags && recording.Frames().CompletedSubmission() < m.pending)
            {
                const HRESULT reason = recording.Device()->GetDeviceRemovedReason();
                return FAILED(reason) ? reason : DXGI_ERROR_WAS_STILL_DRAWING;
            }
            // A retry may arrive while unrelated commands are being recorded.
            if (recording.Frames().CompletedSubmission() < m.pending)
                COPY_TRY(recording.Frames().WaitFor(m.pending, native::FenceWait::Readback));
            if (buffer)
            {
                void* ptr{};
                const D3D12_RANGE read{0, region.w}, empty{};
                COPY_TRY(m.storage->Map(0, &read, &ptr));
                std::memcpy(m.pixels.data(), ptr, region.w);
                m.storage->Unmap(0, &empty);
            }
            else COPY_TRY(native::Texture::ReadPixels(m.storage.Get(), region.desc, index,
                m.pixels.data(), m.pixels.size(), pitch, slice));
            m.storage.Reset();
            m.pending = 0;
        }
        m.data = {m.pixels.data(), pitch, slice};
    }
    m.mode = mode;
    m.index = index;
    *out = m.data;
    return S_OK;
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }

HRESULT Resources::Unmap(Resource* r, UINT index)
{
    if (!r || !r->map.data.pData || index != r->map.index) return E_INVALIDARG;
    auto& m = r->map;
    const auto data = m.data;
    m.data = {};
    if (r->dimension == D3D11_RESOURCE_DIMENSION_BUFFER && static_cast<Buffer*>(r)->desc.Usage == D3D11_USAGE_DYNAMIC)
        r->Native()->Unmap(0, nullptr);
    else if (m.mode != D3D11_MAP_READ)
        return UpdateSubresource(r, index, nullptr, data.pData, data.RowPitch, data.DepthPitch);
    return S_OK;
}
#undef COPY_TRY
}
