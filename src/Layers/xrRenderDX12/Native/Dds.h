#pragma once
#include "Texture.h"

namespace dx12::native
{
// One material image, array, cube or volume. Keep it only if the recording is submitted.
struct Dds
{
    Texture texture;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    UINT skippedMips{};
    UINT64 bytes{}; // Logical texel/block bytes, excluding headers and alignment.

    // Validate the complete file and resolve metadata without recording GPU work.
    HRESULT Inspect(const void*, size_t, UINT skipMips, D3D12_RESOURCE_DESC&);

    // Copies input before returning. Frames retains staging through the fence.
    // skipMips leaves at least one level. A nonzero maxDimension is a hard limit.
    // Failure leaves this object unchanged. Already recorded copies remain safe.
    HRESULT Load(Frames&, const void* data, size_t length, UINT skipMips = 0, UINT maxDimension = 0);
};
}
