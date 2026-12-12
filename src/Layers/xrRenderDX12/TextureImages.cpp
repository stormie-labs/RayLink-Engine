#include "stdafx.h"
#include "../xrRender/dxRenderDeviceRender.h"
#include "../../xrCoop/coop_guarded_call.h"
#include "../../xrEngine/tntQAVI.h"
#include "../../xrEngine/xrTheora_Surface.h"
#include "ShaderLoadTimings.h"
#include "TextureImages.h"

int get_texture_load_lod(LPCSTR name);

ID3DBaseTexture* CRender::texture_load(LPCSTR name, u32& size, bool)
{
    return dx12::LoadMaterialImage(name, size, nullptr);
}

namespace dx12
{
// The decoder writes visible pixels. The mapped resource determines where
// the next row begins, even for an image with power-of-two dimensions.
template<class Fill> void WriteVideoFrame(ID3DTexture2D* surface, Fill fill)
{
    D3D_MAPPED_TEXTURE2D mapped;
    R_CHK(HW.pContext->Map(surface, 0, D3D_MAP_WRITE_DISCARD, 0, &mapped));
    fill(mapped);
    R_CHK(HW.pContext->Unmap(surface, 0));
}

void UploadVideo(ID3DTexture2D* surface, CTheoraSurface& video)
{
    const u32 width = video.Width(true);
    const u32 height = video.Height(true);
    WriteVideoFrame(surface, [&](const D3D_MAPPED_TEXTURE2D& mapped)
    {
        const u32 stride = mapped.RowPitch / sizeof(u32);
        R_ASSERT(stride >= video.Width(false));
        int written = 0;
        video.DecompressFrame(static_cast<u32*>(mapped.pData), stride - width, written);
        VERIFY(u32(written) == height * stride);
    });
}

void UploadVideo(ID3DTexture2D* surface, CAviPlayerCustom& video)
{
    WriteVideoFrame(surface, [&](const D3D_MAPPED_TEXTURE2D& mapped)
    {
        BYTE* source;
        video.GetFrame(&source);
        auto* destination = static_cast<BYTE*>(mapped.pData);
        const size_t bytes = size_t(video.m_dwWidth) * 4;
        for (u32 y = 0; y < video.m_dwHeight; ++y)
            CopyMemory(destination + size_t(y) * mapped.RowPitch, source + y * bytes, bytes);
    });
}

// All DDS paths, including fallback bump maps, transfer reader ownership here.
// Immediate uploads borrow the reader until the upload copy finishes. Deferred
// materials own their bytes until first bind.
ID3DBaseTexture* ReadMaterialDds(char* path, IReader* reader, u32 length, u32& size,
    std::unique_ptr<scene::StagedImage>* staged)
{
    const auto close = [](IReader* file) { FS.r_close(file); };
    const std::unique_ptr<IReader, decltype(close)> input(reader, close);
    xr_strlwr(path);
    const auto lod = get_texture_load_lod(path);
    scene::Image* image = nullptr;
    UINT64 bytes{};
    HRESULT hr;
    if (staged && !RImplementation.o.no_ram_textures)
    {
        auto source = std::make_unique<scene::StagedImage>();
        hr = source->Assign(input->pointer(), length, lod);
        if (SUCCEEDED(hr))
        {
            bytes = source->bytes;
            *staged = std::move(source);
        }
    }
    else
        hr = HW.pDevice->images.LoadImmediate(*HW.pDevice, input->pointer(), length, lod, bytes, &image);
    if (FAILED(hr))
    {
        Msg("! Cannot load DDS %s (0x%08X)", path, unsigned(hr));
        return nullptr;
    }
    size = static_cast<u32>((std::min)(bytes, UINT64(UINT_MAX)));
    return image;
}

bool EnsureTextureLoaded(CTexture& texture)
{
    if (!texture.load.Ready() && !texture.load.Pending()) DEV->textureRegistry.Queue(&texture);
    texture.wait_for_loading();
    // A canceled or rejected request has no worker left to publish the image.
    if (texture.load.Ready()) return true;
    texture.Load();
    texture.wait_for_loading();
    return texture.load.Ready();
}
}

bool CTexture::LoadMaterial()
{
    u32 bytes = 0;
    pSurface = dx12::LoadMaterialImage(*cName, bytes, &staged);
    if (staged)
    {
        desc = staged->desc;
        flags.bLoadedAsStaging = TRUE;
    }
    flags.MemoryUsage = (std::min)(bytes, (1u << 27) - 1);
    return !staged;
}

void CTexture::ProcessStaging()
{
    if (!staged) return;
    dx12::scene::Image* image = nullptr;
    const HRESULT hr = HW.pDevice->images.Load(*HW.pDevice, *staged, &image);
    if (FAILED(hr))
    {
        Msg("! Cannot upload DDS %s (0x%08X)", *cName, unsigned(hr));
        return;
    }
    surface_set(image);
    image->Release();
}

shared_str CTexture::BumpName()
{
    using Read = dx12::scene::TextureLoadState::MetadataRead;
    shared_str name{};
    RL_SHADER_TIME(wait, bumpWait);
    const auto result = load.CopyMetadata(m_bumpmap, name);
    if (result != Read::waited) wait.Discard();
    if (result == Read::early) RL_SHADER_COUNT(earlyReads);
    return name;
}

void CTexture::Load()
{
    if (load.Reserve()) load.Run([this] { LoadTask(); });
}

void CTexture::LoadTask()
{
    char why[256]{};
    if (!coop::guard::call([](void* self) { static_cast<CTexture*>(self)->LoadBody(); }, this, why, sizeof(why)))
        Msg("! [texture] load of '%s' failed: %s", cName.c_str(), why);
    // TextureLoadState publishes completion even when the image is missing.
}
