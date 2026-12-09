#pragma once

#include "Readback.h"
#include "Scene/Encode.h"

namespace dx12::screenshot
{
inline IWriter* Open(LPCSTR path, bool inScreenshots)
{
    IWriter* file = nullptr;
    if (path)
        file = inScreenshots ? FS.w_open("$screenshots$", path) : FS.w_open(path);
    if (!file) Msg("! Cannot write screenshot %s", path ? path : "(null)");
    return file;
}

inline void WriteEncoded(const std::vector<unsigned char>& bytes, LPCSTR path,
    CMemoryWriter* memory, bool inScreenshots)
{
    if (memory)
    {
        memory->w(bytes.data(), u32(bytes.size()));
        return;
    }
    IWriter* file = Open(path, inScreenshots);
    if (!file) return;
    file->w(bytes.data(), u32(bytes.size()));
    FS.w_close(file);
}

inline DXGI_FORMAT DdsFormat(IRender_interface::DxEncoding encoding)
{
    switch (encoding)
    {
    case IRender_interface::eDXE_DXT1: return DXGI_FORMAT_BC1_UNORM;
    case IRender_interface::eDXE_DXT5: return DXGI_FORMAT_BC3_UNORM;
    case IRender_interface::eDXE_BC7: return DXGI_FORMAT_BC7_UNORM;
    default: return DXGI_FORMAT_R8G8B8A8_UNORM;
    }
}

inline void SaveDds(scene::Resource* source, UINT width, UINT height, DXGI_FORMAT format,
    LPCSTR path, CMemoryWriter* memory)
{
    Frame frame;
    if (!width || !height || !frame.Read(source, true)) return;
    if ((width != frame.width || height != frame.height) && !frame.Resample(width, height)) return;
    std::vector<unsigned char> bytes;
    if (Check(scene::EncodeDds(frame.pixels.data(), width, height, format, bytes), "encode DDS"))
        WriteEncoded(bytes, path, memory, false);
}

inline void SaveBitmap(scene::Resource* source)
{
    Frame frame;
    if (!frame.Read(source, true)) return;
    using scene::Bitmap;
    const auto format = ps_r_screenshot_token == 0 ? Bitmap::Jpeg :
        (ps_r_screenshot_token == 1 ? Bitmap::Png : Bitmap::Tga);
    std::vector<unsigned char> bytes;
    if (!Check(scene::EncodeBitmap(frame.pixels.data(), frame.width, frame.height, format, bytes), "encode"))
        return;
    string64 stamp;
    string_path path;
    xr_sprintf(path, sizeof(path), "ss_%s_%s_(%s).%s", Core.UserName, timestamp(stamp),
        g_pGameLevel ? g_pGameLevel->name().c_str() : "mainmenu",
        format == Bitmap::Jpeg ? "jpg" : (format == Bitmap::Png ? "png" : "tga"));
    WriteEncoded(bytes, path, nullptr, true);
}

inline void SaveSquare(scene::Resource* source, scene::Image* staged, LPCSTR name)
{
    if (!name || !staged) { Check(E_INVALIDARG, "save square"); return; }
    if (!Check(HW.pContext->CopyResource(staged, source), "copy")) return;
    Frame frame;
    // Map and cube captures always run Lanczos, even for an already square
    // image. Their TGA writer also pads each row to four bytes.
    if (!frame.Read(staged, true) || !frame.Resample(frame.height, frame.height)) return;
    string_path path;
    strconcat(sizeof(path), path, name, ".tga");
    IWriter* file = Open(path, true);
    if (!file) return;
    TGAdesc tga;
    tga.format = IMG_24B;
    tga.scanlenght = int(frame.width * sizeof(UINT));
    tga.width = int(frame.width);
    tga.height = int(frame.height);
    tga.data = frame.pixels.data();
    tga.maketga(*file);
    FS.w_close(file);
}

inline void Save(scene::Resource* source, CRenderTarget* target, IRender_interface::ScreenshotMode mode,
    LPCSTR name, CMemoryWriter* memory)
{
    switch (mode)
    {
    case IRender_interface::SM_FOR_GAMESAVE:
        SaveDds(source, GAMESAVE_SIZE, GAMESAVE_SIZE, DXGI_FORMAT_BC1_UNORM, name, nullptr);
        break;
    case IRender_interface::SM_FOR_MPSENDING:
        SaveDds(source, SM_FOR_SEND_WIDTH, SM_FOR_SEND_HEIGHT, DXGI_FORMAT_BC1_UNORM, name, memory);
        break;
    case IRender_interface::SM_NORMAL:
        SaveBitmap(source);
        break;
    case IRender_interface::SM_FOR_LEVELMAP:
    case IRender_interface::SM_FOR_CUBEMAP:
        SaveSquare(source, target ? target->t_ss_async : nullptr, name);
        break;
    default:
        break;
    }
}
}
