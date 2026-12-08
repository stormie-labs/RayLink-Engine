#pragma once
#include "Resources.h"

namespace dx12::scene::detail
{
HRESULT AllocateBuffer(ID3D12Device*, UINT64 bytes, D3D12_HEAP_TYPE, D3D12_RESOURCE_FLAGS, ID3D12Resource**);
}
