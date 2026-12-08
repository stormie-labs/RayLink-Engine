#pragma once
#include "Resources.h"
#include <mutex>

namespace dx12::scene
{
struct StagedImage
{
    D3D11_TEXTURE2D_DESC desc{};
    UINT skip{};
    UINT64 bytes{};
    std::vector<unsigned char> file;
    bool rgba{}; // Decoded RGBA8 or original DDS bytes.
    HRESULT Assign(const void*, size_t, UINT lod);
};

// Loader threads share an independent direct list. Publishing only after Submit
// orders first use on the scene queue without waiting for GPU completion.
class Images
{
public:
    HRESULT Load(Resources&, const StagedImage&, Image**);
    HRESULT Rgba(Resources&, UINT width, UINT height, const void*, size_t length, Image**);

private:
    HRESULT Begin(Recorder&);
    HRESULT Finish(HRESULT);
    std::mutex mutex;
    native::Frames uploads;
    ID3D12CommandQueue* queue{};
    UINT slot{};
};

HRESULT PointMips(Resources&, const D3D11_TEXTURE2D_DESC&, const void*, UINT pitch, Image**);
HRESULT ReadColor(Recorder&, Image&, bool alpha, float whiteNits, std::vector<UINT>&);
}
