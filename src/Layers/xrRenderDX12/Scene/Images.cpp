#include "Images.h"
#include "Encode.h"
#include "../Capture.h"
#include <algorithm>
#include <cstring>
#include <new>

namespace dx12::scene
{
using Microsoft::WRL::ComPtr;
HRESULT StagedImage::Assign(const void* data, size_t length, UINT lod)
{
    return Prepare(data, length, lod, true);
}

HRESULT StagedImage::Prepare(const void* data, size_t length, UINT lod, bool retainDds)
try
{
    UINT width{}, height{};
    const HRESULT png = TryDecodePng(data, length, width, height, file);
    if (FAILED(png)) return png;
    if (png == S_OK)
    {
        desc = {width, height, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_STAGING, 0,
                D3D11_CPU_ACCESS_WRITE, 0};
        skip = 0;
        bytes = file.size();
        rgba = true;
        return S_OK;
    }
    native::Dds info;
    D3D12_RESOURCE_DESC d{};
    HRESULT hr = info.Inspect(data, length, lod, d);
    if (FAILED(hr)) return hr;
    const bool cube = info.srv.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBE ||
                      info.srv.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
    if (cube && info.skippedMips)
    {
        hr = info.Inspect(data, length, 0, d);
        if (FAILED(hr)) return hr;
    }
    if (retainDds)
    {
        const auto* p = static_cast<const unsigned char*>(data);
        file.assign(p, p + length);
    }
    desc = {static_cast<UINT>(d.Width),
            d.Height,
            d.MipLevels,
            d.DepthOrArraySize,
            d.Format,
            d.SampleDesc,
            D3D11_USAGE_STAGING,
            0,
            D3D11_CPU_ACCESS_WRITE,
            cube ? UINT(D3D11_RESOURCE_MISC_TEXTURECUBE) : 0u};
    skip = info.skippedMips;
    bytes = info.bytes;
    rgba = false;
    return S_OK;
}
catch (const std::bad_alloc&)
{
    return E_OUTOFMEMORY;
}

namespace
{
constexpr UINT slots = 4;
}
HRESULT Images::Begin(Recorder& rec)
{
    if (!rec.Queue()) return E_INVALIDARG;
    if (!queue)
    {
        HRESULT hr = uploads.Initialize(rec.Device(), rec.Queue(), slots);
        if (FAILED(hr)) return hr;
        queue = rec.Queue();
    }
    if (queue != rec.Queue()) return E_INVALIDARG;
    return uploads.Begin(slot);
}

HRESULT Images::Finish(HRESULT hr)
{
    if (FAILED(hr))
    {
        uploads.Discard();
        return hr;
    }
    hr = uploads.Submit();
    if (SUCCEEDED(hr)) slot = (slot + 1) % slots;
    return hr;
}

HRESULT Images::LoadImmediate(Resources& resources, const void* data, size_t length, UINT lod,
    UINT64& bytes, Image** out)
{
    if (!out) return E_POINTER;
    *out = nullptr;
    StagedImage source;
    HRESULT hr = source.Prepare(data, length, lod, false);
    if (FAILED(hr)) return hr;
    // DDS upload copies each selected mip into fence-owned storage before returning.
    // PNG decoding already owns its RGBA pixels.
    hr = source.rgba ? Load(resources, source, out) : LoadDds(resources, data, length, source.skip, out);
    if (SUCCEEDED(hr)) bytes = source.bytes;
    return hr;
}

HRESULT Images::Load(Resources& resources, const StagedImage& source, Image** out)
{
    if (!out) return E_POINTER;
    *out = nullptr;
    if (source.rgba)
        return Rgba(resources, source.desc.Width, source.desc.Height, source.file.data(), source.file.size(), out);
    return LoadDds(resources, source.file.data(), source.file.size(), source.skip, out);
}

HRESULT Images::LoadDds(Resources& resources, const void* data, size_t length, UINT skip, Image** out)
{
    std::lock_guard<std::mutex> guard(mutex);
    HRESULT hr = Begin(resources.recording);
    if (FAILED(hr)) return hr;
    native::Dds image;
    hr = Finish(image.Load(uploads, data, length, skip));
    return FAILED(hr) ? hr : resources.Import(std::move(image), out);
}

HRESULT Images::Rgba(Resources& resources, UINT width, UINT height, const void* data, size_t length, Image** out)
{
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!width || !height || !data || UINT64(width) * 4 > length / height) return E_INVALIDARG;
    native::Texture image;
    const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                0,
                                width,
                                height,
                                1,
                                1,
                                DXGI_FORMAT_R8G8B8A8_UNORM,
                                {1, 0},
                                D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                D3D12_RESOURCE_FLAG_NONE};
    HRESULT hr = image.Create(resources.recording.Device(), d, D3D12_RESOURCE_STATE_COPY_DEST);
    if (FAILED(hr)) return hr;
    std::lock_guard<std::mutex> guard(mutex);
    hr = Begin(resources.recording);
    if (FAILED(hr)) return hr;
    ComPtr<ID3D12Resource> staging;
    hr = image.Upload(uploads, 0, data, length, size_t(width) * 4, 0, &staging);
    if (SUCCEEDED(hr)) hr = image.Transition(uploads, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    hr = Finish(hr);
    return FAILED(hr) ? hr : resources.Attach(std::move(image), out);
}

HRESULT PointMips(Resources& resources, const D3D11_TEXTURE2D_DESC& desc, const void* data, UINT pitch, Image** out)
try
{
    if (!out) return E_POINTER;
    *out = nullptr;
    UINT w = desc.Width, h = desc.Height;
    if (!w || !h || !data || pitch < UINT64(w) * 4 || desc.ArraySize != 1 || desc.SampleDesc.Count != 1 ||
        (desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM && desc.Format != DXGI_FORMAT_R8G8B8A8_SNORM))
        return E_INVALIDARG;
    std::vector<std::vector<UINT>> storage;
    std::vector<D3D11_SUBRESOURCE_DATA> levels{{data, pitch, 0}};
    while (w > 1 || h > 1)
    {
        const auto* src = static_cast<const unsigned char*>(levels.back().pSysMem);
        const UINT row = levels.back().SysMemPitch;
        const UINT nw = (std::max)(1u, w / 2), nh = (std::max)(1u, h / 2);
        auto& pixels = storage.emplace_back(size_t(nw) * nh);
        for (UINT y = 0; y < nh; ++y)
            for (UINT x = 0; x < nw; ++x)
            {
                const UINT sx = UINT((2ull * x + 1) * w / (2ull * nw)), sy = UINT((2ull * y + 1) * h / (2ull * nh));
                std::memcpy(&pixels[size_t(y) * nw + x], src + size_t(sy) * row + size_t(sx) * 4, 4);
            }
        levels.push_back({pixels.data(), nw * 4, 0});
        w = nw;
        h = nh;
    }
    auto full = desc;
    full.MipLevels = static_cast<UINT>(levels.size());
    return resources.CreateTexture2D(&full, levels.data(), out);
}
catch (const std::bad_alloc&)
{
    return E_OUTOFMEMORY;
}

HRESULT ReadColor(Recorder& rec, Image& image, bool alpha, float whiteNits, std::vector<UINT>& result)
try
{
    const auto d = image.Native()->GetDesc();
    const bool hdr = d.Format == DXGI_FORMAT_R10G10B10A2_UNORM;
    const bool bgra = d.Format == DXGI_FORMAT_B8G8R8A8_UNORM || d.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.SampleDesc.Count != 1 ||
        (!hdr && !bgra && d.Format != DXGI_FORMAT_R8G8B8A8_UNORM && d.Format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB))
        return DXGI_ERROR_UNSUPPORTED;
    const bool resume = rec.List() != nullptr;
    HRESULT hr = rec.Begin();
    if (FAILED(hr)) return hr;
    ComPtr<ID3D12Resource> staging;
    hr = image.Surface().Readback(rec.Frames(), 0, &staging);
    if (FAILED(hr)) return hr;
    hr = rec.Submit(true, native::FenceWait::Readback);
    if (SUCCEEDED(hr) && resume) hr = rec.Begin();
    if (FAILED(hr)) return hr;
    const UINT width = static_cast<UINT>(d.Width);
    result.resize(size_t(width) * d.Height);
    hr = native::Texture::ReadPixels(staging.Get(), d, 0, result.data(), result.size() * 4, size_t(width) * 4, 0);
    if (FAILED(hr)) return hr;
    if (!bgra)
        PackCapture(result.data(), width * 4, width, d.Height, hdr, whiteNits, alpha, result.data());
    else if (!alpha)
        for (auto& pixel : result)
            pixel |= 0xff000000u;
    return S_OK;
}
catch (const std::bad_alloc&)
{
    return E_OUTOFMEMORY;
}
}
