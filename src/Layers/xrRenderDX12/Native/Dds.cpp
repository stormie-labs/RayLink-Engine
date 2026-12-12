#include "Dds.h"
#include "DdsBlocks.h"
#include "Frames.h"
#include <algorithm>
#include <cstring>
#include <new>
#include <utility>

namespace dx12::native
{
namespace
{
using Microsoft::WRL::ComPtr;
using dds_detail::BlockEncoding;
constexpr HRESULT unsupported = HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
constexpr HRESULT invalid = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
constexpr UINT Four(char a, char b, char c, char d)
{
    return UINT(a) | (UINT(b) << 8) | (UINT(c) << 16) | (UINT(d) << 24);
}

// Windows DDS fields are little-endian DWORDs. Copy headers even for unaligned VFS spans.
struct Pixel
{
    UINT size, flags, code, bits, r, g, b, a;
};
struct Header
{
    UINT magic, size, flags, height, width, pitch, depth, levels, reserved[11];
    Pixel pixel;
    UINT caps, caps2, rest[3];
};
struct Extended
{
    UINT format, dimension, misc, count, alpha;
};
static_assert(sizeof(Header) == 128 && sizeof(Extended) == 20);

struct Span
{
    const unsigned char* data;
    size_t length;

    template<class T> bool Read(T& value)
    {
        if (length < sizeof(T)) return false;
        std::memcpy(&value, data, sizeof(T));
        data += sizeof(T);
        length -= sizeof(T);
        return true;
    }
};

DXGI_FORMAT Legacy(const Pixel& p, UINT& mapping, bool& expand)
{
    if (p.flags & 4) // FourCC, including numeric floating-point formats.
    {
        switch (p.code)
        {
        case Four('D','X','T','1'): return DXGI_FORMAT_BC1_UNORM;
        case Four('D','X','T','2'):
        case Four('D','X','T','3'): return DXGI_FORMAT_BC2_UNORM;
        case Four('D','X','T','4'):
        case Four('D','X','T','5'): return DXGI_FORMAT_BC3_UNORM;
        case Four('A','T','I','1'):
        case Four('B','C','4','U'): return DXGI_FORMAT_BC4_UNORM;
        case Four('B','C','4','S'): return DXGI_FORMAT_BC4_SNORM;
        case Four('A','T','I','2'):
        case Four('B','C','5','U'): return DXGI_FORMAT_BC5_UNORM;
        case Four('B','C','5','S'): return DXGI_FORMAT_BC5_SNORM;
        case 36: return DXGI_FORMAT_R16G16B16A16_UNORM;
        case 110: return DXGI_FORMAT_R16G16B16A16_SNORM;
        case 111: return DXGI_FORMAT_R16_FLOAT;
        case 112: return DXGI_FORMAT_R16G16_FLOAT;
        case 113: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case 114: return DXGI_FORMAT_R32_FLOAT;
        case 115: return DXGI_FORMAT_R32G32_FLOAT;
        case 116: return DXGI_FORMAT_R32G32B32A32_FLOAT;
        default: return DXGI_FORMAT_UNKNOWN;
        }
    }
    constexpr UINT one = D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1;
    if ((p.flags & 0x20000) && !p.g && !p.b) // Luminance replicates into RGB.
    {
        mapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(0, 0, 0, p.a ? 1u : one);
        if (p.bits == 8 && p.r == 255 && !p.a) return DXGI_FORMAT_R8_UNORM;
        if (p.bits == 16 && p.r == 65535 && !p.a) return DXGI_FORMAT_R16_UNORM;
        if (p.bits == 16 && p.r == 255 && p.a == 0xff00) return DXGI_FORMAT_R8G8_UNORM;
    }
    if ((p.flags & 2) && p.bits == 8) return DXGI_FORMAT_A8_UNORM;
    if (!(p.flags & 0x40)) return DXGI_FORMAT_UNKNOWN;
    if (p.bits == 16 && p.r == 0xf800 && p.g == 0x7e0 && p.b == 31 && !p.a)
        return DXGI_FORMAT_B5G6R5_UNORM;
    if (p.bits == 16 && p.r == 0x7c00 && p.g == 0x3e0 && p.b == 31 && p.a == 0x8000)
        return DXGI_FORMAT_B5G5R5A1_UNORM;
    if (p.bits == 32 && p.r == 65535 && p.g == 0xffff0000 && !p.b && !p.a)
        return DXGI_FORMAT_R16G16_UNORM;
    if (p.g != 0xff00 || !((p.bits == 24 && !p.a) ||
        (p.bits == 32 && (!p.a || p.a == 0xff000000)))) return DXGI_FORMAT_UNKNOWN;
    expand = p.bits == 24;
    if (!p.a) mapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(0, 1, 2, one);
    if (p.r == 255 && p.b == 0xff0000) return DXGI_FORMAT_R8G8B8A8_UNORM;
    if (p.b == 255 && p.r == 0xff0000) return DXGI_FORMAT_B8G8R8A8_UNORM;
    return DXGI_FORMAT_UNKNOWN;
}

struct Unit
{
    UINT edge, bytes;
};

Unit Storage(DXGI_FORMAT format)
{
    switch (format)
    {
    case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC1_UNORM_SRGB:
    case DXGI_FORMAT_BC4_UNORM: case DXGI_FORMAT_BC4_SNORM:
        return {4, 8};
    case DXGI_FORMAT_BC2_UNORM: case DXGI_FORMAT_BC2_UNORM_SRGB:
    case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC3_UNORM_SRGB:
    case DXGI_FORMAT_BC5_UNORM: case DXGI_FORMAT_BC5_SNORM:
    case DXGI_FORMAT_BC6H_UF16: case DXGI_FORMAT_BC6H_SF16:
    case DXGI_FORMAT_BC7_UNORM: case DXGI_FORMAT_BC7_UNORM_SRGB:
        return {4, 16};
    case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R8_SNORM: case DXGI_FORMAT_A8_UNORM:
        return {1, 1};
    case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R16_UNORM: case DXGI_FORMAT_R16_SNORM: case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_B5G6R5_UNORM: case DXGI_FORMAT_B5G5R5A1_UNORM: case DXGI_FORMAT_B4G4R4A4_UNORM:
        return {1, 2};
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
    case DXGI_FORMAT_R16G16_UNORM: case DXGI_FORMAT_R16G16_SNORM: case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R9G9B9E5_SHAREDEXP: case DXGI_FORMAT_R32_FLOAT:
        return {1, 4};
    case DXGI_FORMAT_R16G16B16A16_UNORM: case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R32G32_FLOAT:
        return {1, 8};
    case DXGI_FORMAT_R32G32B32_FLOAT: return {1, 12};
    case DXGI_FORMAT_R32G32B32A32_FLOAT: return {1, 16};
    default: return {};
    }
}

void View(D3D12_SHADER_RESOURCE_VIEW_DESC& srv, bool cube, UINT layers, UINT levels)
{
    if (cube && layers == 6)
    {
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
        srv.TextureCube = {0, levels, 0};
    }
    else if (cube)
    {
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
        srv.TextureCubeArray = {0, levels, 0, layers / 6, 0};
    }
    else if (layers > 1)
    {
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        srv.Texture2DArray = {0, levels, 0, layers, 0, 0};
    }
    else
    {
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Texture2D = {0, levels, 0, 0};
    }
}

UINT Extent(UINT base, UINT mip) { return (std::max)(1u, base >> mip); }

BlockEncoding DecodableBlocks(DXGI_FORMAT format)
{
    switch (format)
    {
    case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC1_UNORM_SRGB: return BlockEncoding::bc1;
    case DXGI_FORMAT_BC2_UNORM: case DXGI_FORMAT_BC2_UNORM_SRGB: return BlockEncoding::bc2;
    case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC3_UNORM_SRGB: return BlockEncoding::bc3;
    default: return BlockEncoding::none;
    }
}

DXGI_FORMAT DecodedFormat(DXGI_FORMAT format)
{
    switch (format)
    {
    case DXGI_FORMAT_BC1_UNORM_SRGB:
    case DXGI_FORMAT_BC2_UNORM_SRGB:
    case DXGI_FORMAT_BC3_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    default:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    }
}

struct Level
{
    size_t offset, pitch, inputRows, width, height, depth;
};

HRESULT UploadConverted(Dds& image, Frames& frames, UINT index, const unsigned char* source,
    const Level& level, BlockEncoding blocks, std::vector<unsigned char>& rgba)
{
    const size_t pitch = level.width * 4;
    const size_t rows = level.height;
    const size_t slicePitch = pitch * rows;
    rgba.resize(slicePitch * level.depth);
    if (blocks != BlockEncoding::none)
        dds_detail::DecodeBlocks(blocks, source, level.pitch, rgba.data(), level.width, rows);
    else
    {
        const size_t inputSlice = level.pitch * level.inputRows;
        for (size_t slice = 0; slice < level.depth; ++slice)
        {
            for (size_t y = 0; y < rows; ++y)
            {
                auto* dst = rgba.data() + slice * slicePitch + y * pitch;
                auto* src = source + slice * inputSlice + y * level.pitch;
                for (size_t x = 0; x < pitch; x += 4, src += 3)
                {
                    std::memcpy(dst + x, src, 3);
                    dst[x + 3] = 255;
                }
            }
        }
    }
    ComPtr<ID3D12Resource> staging;
    return image.texture.Upload(frames, index, rgba.data(), rgba.size(), pitch, slicePitch, &staging);
}
struct Plan
{
    Span payload{};
    Level layout[D3D12_REQ_MIP_LEVELS]{};
    size_t stride{};
    bool expand{};
    BlockEncoding blocks{};
    D3D12_RESOURCE_DESC desc{};
};

HRESULT UploadDds(Dds& image, Frames& frames, const Plan& plan)
{
    const UINT layers = plan.desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : plan.desc.DepthOrArraySize;
    const UINT skip = image.skippedMips;
    const UINT levels = skip + plan.desc.MipLevels;
    if (!plan.expand && plan.blocks == BlockEncoding::none)
    {
        std::vector<TextureUpload> sources;
        sources.reserve(layers * plan.desc.MipLevels);
        for (UINT layer = 0; layer < layers; ++layer)
        {
            const auto* base = plan.payload.data + layer * plan.stride;
            for (UINT mip = skip; mip < levels; ++mip)
            {
                const auto& level = plan.layout[mip];
                const size_t slicePitch = level.pitch * level.inputRows;
                sources.push_back({base + level.offset, slicePitch * level.depth, level.pitch, slicePitch});
            }
        }
        return image.texture.UploadAll(frames, sources.data(), static_cast<UINT>(sources.size()));
    }

    // Keep only one converted mip in CPU memory while the copies are recorded.
    UINT index = 0;
    std::vector<unsigned char> rgba;
    for (UINT layer = 0; layer < layers; ++layer)
    {
        const auto* base = plan.payload.data + layer * plan.stride;
        for (UINT mip = skip; mip < levels; ++mip)
        {
            const auto& level = plan.layout[mip];
            const HRESULT hr = UploadConverted(image, frames, index++, base + level.offset, level, plan.blocks, rgba);
            if (FAILED(hr)) return hr;
        }
    }
    return S_OK;
}

HRESULT Parse(Plan& plan, Dds& next, const void* data, size_t length, UINT skipMips, UINT maxDimension)
{
    if (!data) return E_INVALIDARG;
    auto& payload = plan.payload;
    payload = {static_cast<const unsigned char*>(data),length};
    Header h{};
    if (!payload.Read(h) || h.magic != Four('D','D','S',' ') || h.size != 124 ||
        h.pixel.size != sizeof(Pixel) || !h.width || !h.height) return invalid;
    next.srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    auto& expand = plan.expand;
    bool cube = (h.caps2 & 0x200) != 0;
    bool volume = (h.caps2 & 0x200000) != 0;
    UINT count = 1;
    if ((h.pixel.flags & 4) && h.pixel.code == Four('D','X','1','0'))
    {
        Extended ext{};
        if (!payload.Read(ext) || !ext.count) return invalid;
        switch (ext.dimension)
        {
        case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
            if (h.height != 1 || (ext.misc & 4)) return invalid;
            break; // Material lookup tables use the engine's 2D sampling path.
        case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
        case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
            break;
        default:
            return unsupported;
        }
        volume = ext.dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
        cube = (ext.misc & 4) != 0;
        count = ext.count;
        next.srv.Format = static_cast<DXGI_FORMAT>(ext.format);
    }
    else
    {
        if ((h.caps2 & 0xfc00) != (cube ? 0xfc00u : 0u)) return invalid;
        next.srv.Format = Legacy(h.pixel, next.srv.Shader4ComponentMapping, expand);
    }
    const Unit unit = Storage(next.srv.Format);
    if (!unit.edge) return unsupported;
    if (volume)
    {
        if (cube || count != 1 || !h.depth) return invalid;
        if (unit.edge != 1) return unsupported;
    }
    else if (h.depth > 1)
        return invalid;
    const UINT baseDepth = volume ? h.depth : 1;
    const UINT faces = cube ? 6u : 1u;
    if ((cube && h.width != h.height) || count > D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION / faces)
        return invalid;
    const UINT layers = faces * count;
    const UINT largest = (std::max)({h.width, h.height, baseDepth});
    const UINT dimensionLimit = volume ? D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION : D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION;
    const UINT levels = h.levels ? h.levels : 1;
    if (largest > dimensionLimit || levels > D3D12_REQ_MIP_LEVELS ||
        !(largest >> (levels - 1))) return invalid;
    const auto aligned = [&](UINT mip)
    {
        return Extent(h.width, mip) % unit.edge == 0 && Extent(h.height, mip) % unit.edge == 0;
    };
    UINT skip = (std::min)(skipMips, levels - 1);
    // Keep a valid block-aligned base on devices without unaligned BC support.
    while (skip && !aligned(skip)) --skip;
    if (maxDimension)
    {
        while (skip < levels && Extent(largest, skip) > maxDimension) ++skip;
        if (skip == levels) return unsupported;
        UINT gpuMip = skip;
        while (gpuMip < levels && !aligned(gpuMip)) ++gpuMip;
        if (gpuMip < levels)
            skip = gpuMip;
        else if (DecodableBlocks(next.srv.Format) == BlockEncoding::none)
            return unsupported;
    }
    if (!aligned(skip))
    {
        plan.blocks = DecodableBlocks(next.srv.Format);
        if (plan.blocks != BlockEncoding::none)
            next.srv.Format = DecodedFormat(next.srv.Format);
    }

    // DDS orders a complete mip chain per face. Bound the entire file before allocating GPU memory.
    auto& layout = plan.layout;
    auto& stride = plan.stride;
    for (UINT mip = 0; mip < levels; ++mip)
    {
        const size_t width = Extent(h.width, mip);
        const size_t height = Extent(h.height, mip);
        const size_t depth = Extent(baseDepth, mip);
        const size_t cols = (width + unit.edge - 1) / unit.edge;
        const size_t rows = (height + unit.edge - 1) / unit.edge;
        const size_t rowBytes = cols * unit.bytes;
        size_t pitch = expand ? cols * 3 : rowBytes;
        if (!mip && unit.edge == 1 && (h.flags & 8))
        {
            if (h.pitch < pitch) return invalid;
            if (levels > 1 && h.pitch != pitch) return unsupported; // Lower pitches are ambiguous.
            pitch = h.pitch;
        }
        if (pitch > (payload.length - stride) / rows / depth) return invalid;
        layout[mip] = {stride, pitch, rows, width, height, depth};
        stride += pitch * rows * depth;
        if (mip >= skip)
        {
            const size_t outputBytes = plan.blocks != BlockEncoding::none ? width * height * 4 : rowBytes * rows;
            next.bytes += UINT64(outputBytes) * layers * depth;
        }
    }
    if (stride > payload.length / layers) return invalid;

    const auto dimension = volume ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    const UINT depthOrLayers = volume ? Extent(baseDepth, skip) : layers;
    plan.desc = {dimension,0,
        Extent(h.width,skip),Extent(h.height,skip),static_cast<UINT16>(depthOrLayers),
        static_cast<UINT16>(levels-skip),next.srv.Format,{1,0},
        D3D12_TEXTURE_LAYOUT_UNKNOWN,D3D12_RESOURCE_FLAG_NONE};
    next.skippedMips = skip;
    if (volume)
    {
        next.srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        next.srv.Texture3D = {0, levels - skip, 0};
    }
    else
        View(next.srv,cube,layers,levels-skip);
    return S_OK;
}
}

HRESULT Dds::Inspect(const void* data,size_t length,UINT skipMips,D3D12_RESOURCE_DESC& desc)
{
    Plan plan;
    Dds next;
    HRESULT hr = Parse(plan,next,data,length,skipMips,0);
    if (FAILED(hr)) return hr;
    desc = plan.desc;
    *this = std::move(next);
    return S_OK;
}

HRESULT Dds::Load(Frames& frames,const void* data,size_t length,UINT skipMips,UINT maxDimension)
try
{
    auto* list = frames.List();
    if (!list) return E_INVALIDARG;
    Plan plan;
    Dds next;
    HRESULT hr = Parse(plan,next,data,length,skipMips,maxDimension);
    if (FAILED(hr)) return hr;
    ComPtr<ID3D12Device> device;
    hr = list->GetDevice(IID_PPV_ARGS(&device));
    if (FAILED(hr)) return hr;
    hr = next.texture.Create(device.Get(),plan.desc,D3D12_RESOURCE_STATE_COPY_DEST);
    if (FAILED(hr)) return hr;
    hr = UploadDds(next, frames, plan);
    if (FAILED(hr)) return hr;
    hr = next.texture.Transition(frames, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    if (FAILED(hr)) return hr;
    *this = std::move(next);
    return S_OK;
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}
