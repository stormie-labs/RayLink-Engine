#pragma once
#include "../Native/Layout.h"

namespace dx12::scene
{
// The context's CPU scratch heap is written only by nullImage. Real views
// supply their own handles. Track the descriptor shape at the physical slot,
// independent of which material, stage or shader register requested it.
class NullImageSlot
{
    D3D_SRV_DIMENSION dimension{};
    D3D_SHADER_INPUT_TYPE input{};
    D3D_RESOURCE_RETURN_TYPE result{};
    UINT stride{};
    bool valid{};

public:
    template<class Write>
    HRESULT Ensure(const native::Register& slot, Write write)
    {
        if (valid && dimension == slot.dimension && input == slot.input &&
            result == slot.returnType && stride == slot.structureStride)
            return S_OK;

        valid = false;
        const HRESULT hr = write();
        if (FAILED(hr)) return hr;
        dimension = slot.dimension;
        input = slot.input;
        result = slot.returnType;
        stride = slot.structureStride;
        valid = true;
        return hr;
    }
};
}
