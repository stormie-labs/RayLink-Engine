#pragma once

#include <new>
#include <vector>

extern float ps_r4_hdr10_whitepoint_nits;

namespace dx12::screenshot
{
inline bool Check(HRESULT result, LPCSTR operation)
{
    if (SUCCEEDED(result)) return true;
    Msg("! Cannot %s screenshot (0x%08X)", operation, unsigned(result));
    return false;
}

// Owned, tightly packed BGRA8. A deferred capture reads the retained staging
// image, never the current back buffer. ReadColor packs in place and resumes
// an active recording, avoiding the separate full-frame CPU copy kept by Map.
struct Frame
{
    UINT width = 0, height = 0;
    std::vector<UINT> pixels;

    bool Read(scene::Resource* source, bool preserveAlpha)
    {
        auto* image = static_cast<scene::Image*>(source);
        if (!image || !image->Native()) return Check(E_INVALIDARG, "read");
        const auto desc = image->Native()->GetDesc();
        if (!Check(scene::ReadColor(HW.pContext->Recording(), *image, preserveAlpha,
                ps_r4_hdr10_whitepoint_nits, pixels), "read"))
            return false;
        width = UINT(desc.Width);
        height = desc.Height;
        return true;
    }

    bool Resample(UINT w, UINT h)
    try
    {
        std::vector<UINT> resized(size_t(w) * h);
        imf_Process(resized.data(), w, h, pixels.data(), width, height, imf_lanczos3);
        pixels.swap(resized);
        width = w;
        height = h;
        return true;
    }
    catch (const std::bad_alloc&)
    {
        return Check(E_OUTOFMEMORY, "resize");
    }
};

inline void WriteAsync(scene::Image* staged, CMemoryWriter& memory)
{
    Frame frame;
    if (!frame.Read(staged, false)) return;
    memory.w(&frame.width, sizeof(frame.width));
    memory.w(&frame.height, sizeof(frame.height));
    memory.w(frame.pixels.data(), u32(frame.pixels.size() * sizeof(UINT)));
}
}
