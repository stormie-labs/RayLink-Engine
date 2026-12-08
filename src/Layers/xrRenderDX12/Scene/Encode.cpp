#include "Encode.h"
#include <wincodec.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <new>

namespace dx12::scene
{
namespace
{
using Microsoft::WRL::ComPtr;
using Bytes = std::vector<unsigned char>;
using Color = std::array<int, 4>;
using Block = std::array<Color, 16>;
Color Channels(UINT p)
{
    return {int((p >> 16) & 255), int((p >> 8) & 255), int(p & 255), int(p >> 24)};
}
UINT Pack(Color c)
{
    return UINT(c[2]) | (UINT(c[1]) << 8) | (UINT(c[0]) << 16) | (UINT(c[3]) << 24);
}
int Distance(Color a, Color b, int channels)
{
    int sum = 0;
    for (int i = 0; i < channels; ++i)
    {
        int d = a[i] - b[i];
        sum += d * d;
    }
    return sum;
}
void Endpoints(const Block& block, int channels, Color& a, Color& b)
{
    a = b = block[0];
    for (const auto& p : block)
        if (Distance(p, a, channels) > Distance(b, a, channels)) b = p;
    for (const auto& p : block)
        if (Distance(p, b, channels) > Distance(a, b, channels)) a = p;
}

struct Bits
{
    unsigned char* dst;
    UINT position{};
    void Put(UINT value, UINT count)
    {
        for (UINT i = 0; i < count; ++i, ++position)
            dst[position / 8] |= static_cast<unsigned char>(((value >> i) & 1u) << (position % 8));
    }
};

template<size_t N> UINT Nearest(const Color& p, const std::array<Color, N>& palette, int channels)
{
    UINT best = 0;
    for (UINT i = 1; i < N; ++i)
        if (Distance(p, palette[i], channels) < Distance(p, palette[best], channels)) best = i;
    return best;
}

UINT Rgb565(Color c)
{
    return UINT(((c[0] >> 3) << 11) | ((c[1] >> 2) << 5) | (c[2] >> 3));
}
Color Expand(UINT c)
{
    return {int(c >> 11) * 255 / 31, int((c >> 5) & 63) * 255 / 63, int(c & 31) * 255 / 31, 255};
}

void ColorBlock(const Block& block, Bits& bits)
{
    Color a, b;
    Endpoints(block, 3, a, b);
    UINT high = Rgb565(a), low = Rgb565(b);
    if (high < low) std::swap(high, low);
    if (high == low)
    {
        if (high < 65535)
            ++high;
        else
            --low;
    }
    bits.Put(high, 16);
    bits.Put(low, 16);
    std::array<Color, 4> palette{Expand(high), Expand(low)};
    for (int i = 0; i < 3; ++i)
    {
        palette[2][i] = (2 * palette[0][i] + palette[1][i]) / 3;
        palette[3][i] = (palette[0][i] + 2 * palette[1][i]) / 3;
    }
    for (const auto& p : block)
        bits.Put(Nearest(p, palette, 3), 2);
}

void AlphaBlock(const Block& block, Bits& bits)
{
    int low = 255, high = 0;
    for (const auto& p : block)
    {
        low = (std::min)(low, p[3]);
        high = (std::max)(high, p[3]);
    }
    bits.Put(high, 8);
    bits.Put(low, 8);
    for (const auto& p : block)
    {
        const int k = high == low ? 0 : ((high - p[3]) * 7 + (high - low) / 2) / (high - low);
        bits.Put(k == 0 ? 0 : (k == 7 ? 1 : UINT(k + 1)), 3);
    }
}

// BC7 mode 6 uses one RGBA line, one shared low bit per endpoint and a
// shortened first index. Reverse the line when the first index would need bit 3.
void Bc7(const Block& block, Bits& bits)
{
    Color a, b;
    Endpoints(block, 4, a, b);
    for (auto* c : {&a, &b})
    {
        const int bit = (*c)[3] & 1;
        for (auto& v : *c)
            v = (v & 254) | bit;
    }
    constexpr int weights[]{0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};
    std::array<Color, 16> palette{};
    for (int i = 0; i < 16; ++i)
        for (int j = 0; j < 4; ++j)
            palette[i][j] = ((64 - weights[i]) * a[j] + weights[i] * b[j] + 32) / 64;
    const bool reverse = Nearest(block[0], palette, 4) >= 8;
    if (reverse) std::swap(a, b);
    bits.Put(64, 7);
    for (int j = 0; j < 4; ++j)
    {
        bits.Put(a[j] >> 1, 7);
        bits.Put(b[j] >> 1, 7);
    }
    bits.Put(a[3], 1);
    bits.Put(b[3], 1);
    for (UINT i = 0; i < 16; ++i)
    {
        const UINT index = Nearest(block[i], palette, 4);
        bits.Put(reverse ? 15 - index : index, i ? 4 : 3);
    }
}

bool Valid(const UINT* p, UINT w, UINT h)
{
    return p && w && h && w <= 16384 && h <= 16384;
}

struct Apartment
{
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ~Apartment()
    {
        if (SUCCEEDED(hr)) CoUninitialize();
    }
};
}

HRESULT TryDecodePng(const void* data, size_t length, UINT& width, UINT& height, Bytes& out)
try
{
    constexpr BYTE signature[]{137, 80, 78, 71, 13, 10, 26, 10};
    if (!data || length < sizeof(signature) || std::memcmp(data, signature, sizeof(signature))) return S_FALSE;
    // WIC may return pixels from a truncated stream. Require the complete terminal IEND chunk.
    constexpr BYTE end[]{0, 0, 0, 0, 'I', 'E', 'N', 'D', 174, 66, 96, 130};
    const auto* encoded = static_cast<const BYTE*>(data);
    if (length < 33 + sizeof(end) || length > MAXDWORD ||
        std::memcmp(encoded + length - sizeof(end), end, sizeof(end))) return WINCODEC_ERR_BADIMAGE;
    // The PNG IHDR bit depth is byte 24. Never silently quantize a 16-bit material.
    if (encoded[24] > 8) return WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT;
    Apartment init;
    if (FAILED(init.hr) && init.hr != RPC_E_CHANGED_MODE) return init.hr;
    ComPtr<IWICImagingFactory> factory;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICBitmapSource> rgba;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    if (SUCCEEDED(hr)) hr = factory->CreateStream(&stream);
    // The decoder only reads. The stream and all dependent objects die before the input is released.
    if (SUCCEEDED(hr)) hr = stream->InitializeFromMemory(const_cast<BYTE*>(encoded), static_cast<DWORD>(length));
    if (SUCCEEDED(hr)) hr = CoCreateInstance(CLSID_WICPngDecoder, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&decoder));
    if (SUCCEEDED(hr)) hr = decoder->Initialize(stream.Get(), WICDecodeMetadataCacheOnDemand);
    if (SUCCEEDED(hr)) hr = decoder->GetFrame(0, &frame);
    UINT w{}, h{};
    if (SUCCEEDED(hr)) hr = frame->GetSize(&w, &h);
    if (FAILED(hr)) return hr;
    if (!w || !h || w > 16384 || h > 16384) return WINCODEC_ERR_IMAGESIZEOUTOFRANGE;
    // LUT values are data. Convert channel layout without a color transform or premultiplication.
    hr = WICConvertBitmapSource(GUID_WICPixelFormat32bppRGBA, frame.Get(), &rgba);
    if (FAILED(hr)) return hr;
    Bytes pixels(size_t(w) * h * 4);
    hr = rgba->CopyPixels(nullptr, w * 4, static_cast<UINT>(pixels.size()), pixels.data());
    if (FAILED(hr)) return hr;
    width = w;
    height = h;
    out.swap(pixels);
    return S_OK;
}
catch (const std::bad_alloc&)
{
    return E_OUTOFMEMORY;
}

HRESULT EncodeBitmap(const UINT* pixels, UINT width, UINT height, Bitmap format, Bytes& out)
try
{
    if (!Valid(pixels, width, height)) return E_INVALIDARG;
    Bytes bgr(size_t(width) * height * 3);
    for (size_t i = 0; i < bgr.size() / 3; ++i)
        std::memcpy(bgr.data() + 3 * i, pixels + i, 3);
    if (format == Bitmap::Tga)
    {
        out.assign(18, 0);
        out[2] = 2;
        std::memcpy(out.data() + 12, &width, 2);
        std::memcpy(out.data() + 14, &height, 2);
        out[16] = 24;
        out[17] = 32;
        out.insert(out.end(), bgr.begin(), bgr.end());
        return S_OK;
    }
    Apartment init;
    if (FAILED(init.hr) && init.hr != RPC_E_CHANGED_MODE) return init.hr;
    ComPtr<IWICImagingFactory> factory;
    ComPtr<IStream> stream;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    if (SUCCEEDED(hr)) hr = CreateStreamOnHGlobal(nullptr, TRUE, &stream);
    if (SUCCEEDED(hr))
        hr = factory->CreateEncoder(format == Bitmap::Jpeg ? GUID_ContainerFormatJpeg : GUID_ContainerFormatPng,
                                    nullptr, &encoder);
    if (SUCCEEDED(hr)) hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    if (SUCCEEDED(hr)) hr = encoder->CreateNewFrame(&frame, nullptr);
    if (SUCCEEDED(hr)) hr = frame->Initialize(nullptr);
    if (SUCCEEDED(hr)) hr = frame->SetSize(width, height);
    GUID layout = GUID_WICPixelFormat24bppBGR;
    if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&layout);
    if (SUCCEEDED(hr) && layout != GUID_WICPixelFormat24bppBGR) return WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT;
    if (SUCCEEDED(hr)) hr = frame->WritePixels(height, width * 3, static_cast<UINT>(bgr.size()), bgr.data());
    if (SUCCEEDED(hr)) hr = frame->Commit();
    if (SUCCEEDED(hr)) hr = encoder->Commit();
    STATSTG stat{};
    if (SUCCEEDED(hr)) hr = stream->Stat(&stat, STATFLAG_NONAME);
    if (SUCCEEDED(hr)) hr = stream->Seek({}, STREAM_SEEK_SET, nullptr);
    if (FAILED(hr)) return hr;
    if (stat.cbSize.HighPart || !stat.cbSize.LowPart) return E_FAIL;
    out.resize(stat.cbSize.LowPart);
    ULONG read{};
    hr = stream->Read(out.data(), stat.cbSize.LowPart, &read);
    return FAILED(hr) ? hr : (read == out.size() ? S_OK : E_FAIL);
}
catch (const std::bad_alloc&)
{
    return E_OUTOFMEMORY;
}

HRESULT EncodeDds(const UINT* pixels, UINT width, UINT height, DXGI_FORMAT format, Bytes& out)
try
{
    if (!Valid(pixels, width, height)) return E_INVALIDARG;
    const bool raw = format == DXGI_FORMAT_R8G8B8A8_UNORM;
    const bool bc7 = format == DXGI_FORMAT_BC7_UNORM;
    const bool bc3 = format == DXGI_FORMAT_BC3_UNORM;
    if (!raw && !bc7 && !bc3 && format != DXGI_FORMAT_BC1_UNORM) return E_INVALIDARG;
    const UINT blockSize = bc7 || bc3 ? 16 : 8;
    UINT levels = 1;
    if (raw)
        for (UINT n = (std::max)(width, height); n > 1; n /= 2)
            ++levels;
    std::array<UINT, 37> header{};
    header[0] = 0x20534444;
    header[1] = 124;
    header[2] = 0x1007 | (raw ? 8 : 0x80000) | (levels > 1 ? 0x20000 : 0);
    header[3] = height;
    header[4] = width;
    header[5] = raw ? width * 4 : ((width + 3) / 4) * ((height + 3) / 4) * blockSize;
    header[7] = levels;
    header[19] = 32;
    header[20] = raw ? 65 : 4;
    header[27] = levels > 1 ? 0x401008 : 0x1000;
    if (raw)
    {
        header[22] = 32;
        header[23] = 255;
        header[24] = 0xff00;
        header[25] = 0xff0000;
        header[26] = 0xff000000;
    }
    else
        header[21] = bc7 ? 0x30315844 : (bc3 ? 0x35545844 : 0x31545844);
    if (bc7)
    {
        header[32] = format;
        header[33] = 3;
        header[35] = 1;
        header[36] = 1;
    }
    out.resize(bc7 ? 148 : 128);
    std::memcpy(out.data(), header.data(), out.size());
    if (!raw)
    {
        size_t offset = out.size();
        out.resize(offset + header[5], 0);
        for (UINT y = 0; y < height; y += 4)
            for (UINT x = 0; x < width; x += 4)
            {
                Block block{};
                for (UINT i = 0; i < 16; ++i)
                    block[i] = Channels(
                        pixels[size_t((std::min)(height - 1, y + i / 4)) * width + (std::min)(width - 1, x + i % 4)]);
                Bits bits{out.data() + offset};
                if (bc7)
                    Bc7(block, bits);
                else
                {
                    if (bc3) AlphaBlock(block, bits);
                    ColorBlock(block, bits);
                }
                offset += blockSize;
            }
        return S_OK;
    }
    std::vector<UINT> current(pixels, pixels + size_t(width) * height);
    for (;;)
    {
        const size_t start = out.size();
        out.resize(start + current.size() * 4);
        for (size_t i = 0; i < current.size(); ++i)
        {
            const auto c = Channels(current[i]);
            for (UINT j = 0; j < 4; ++j)
                out[start + i * 4 + j] = static_cast<unsigned char>(c[j]);
        }
        if (width == 1 && height == 1) break;
        const UINT nw = (std::max)(1u, width / 2), nh = (std::max)(1u, height / 2);
        std::vector<UINT> next(size_t(nw) * nh);
        for (UINT y = 0; y < nh; ++y)
            for (UINT x = 0; x < nw; ++x)
            {
                Color sum{};
                int count = 0;
                for (UINT j = y * height / nh; j < (y + 1) * height / nh; ++j)
                    for (UINT i = x * width / nw; i < (x + 1) * width / nw; ++i)
                    {
                        const auto c = Channels(current[size_t(j) * width + i]);
                        for (UINT k = 0; k < 4; ++k)
                            sum[k] += c[k];
                        ++count;
                    }
                for (auto& v : sum)
                    v = (v + count / 2) / count;
                next[size_t(y) * nw + x] = Pack(sum);
            }
        current.swap(next);
        width = nw;
        height = nh;
    }
    return S_OK;
}
catch (const std::bad_alloc&)
{
    return E_OUTOFMEMORY;
}
}
