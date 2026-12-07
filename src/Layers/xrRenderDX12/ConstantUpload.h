#pragma once
#include "ConstantBindings.h"
#include "Failure.h"

namespace dx12
{
// Return true when the ordinary dynamic-buffer upload can be skipped.
// A clean shadow still needs a new snapshot when its old page is retired.
inline bool PrepareConstant(ConstantRange& range, const void* shadow, UINT bytes, bool& dirty)
{
    static bool reportedUpload = false;
    static bool reportedFallback = false;
    const UINT64 epoch = ConstantGeneration();
    const HRESULT status = TryPrepareConstant(range, shadow, bytes, dirty, epoch);
    Require(status, "UploadConstant");
    if (status == S_OK)
    {
        if (!reportedUpload && range.buffer)
        {
            Msg("* DX12 constants: persistent upload active");
            reportedUpload = true;
        }
        return true;
    }
    if (!reportedFallback)
    {
        Msg("! DX12 constants: dynamic fallback (%s)",
            ConstantGeneration() ? "page full or unsupported size" :
            epoch ? "upload page creation failed" : "offset binding unavailable");
        reportedFallback = true;
    }

    return false;
}
}
