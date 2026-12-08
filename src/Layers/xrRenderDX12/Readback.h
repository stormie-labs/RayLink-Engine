#pragma once

#include "Capture.h"
extern float ps_r4_hdr10_whitepoint_nits;

static bool ReadCapture(dx12::scene::Image* texture, bool preserveAlpha,
    D3D11_TEXTURE2D_DESC& desc, xr_vector<unsigned>& pixels)
{
    texture->GetDesc(&desc);
    pixels.resize(size_t(desc.Width) * desc.Height);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    const bool resume = HW.pContext->Recording().List() != nullptr;
    const HRESULT result = HW.pContext->Map(texture, 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(result))
    {
        Msg("! Screenshot readback failed 0x%08X", unsigned(result));
        return false;
    }
    dx12::PackCapture(mapped.pData, mapped.RowPitch, desc.Width, desc.Height,
        desc.Format == DXGI_FORMAT_R10G10B10A2_UNORM, ps_r4_hdr10_whitepoint_nits, preserveAlpha, pixels.data());
    if (FAILED(HW.pContext->Unmap(texture, 0))) return false;
    return !resume || SUCCEEDED(HW.pContext->Recording().Begin());
}
