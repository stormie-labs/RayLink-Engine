#pragma once

#include "MipBias.h"
#include "../xrRenderDX12/Scene/Context.h"

namespace RayLinkFsr
{
float GeometryMipBias();

// One optional variant per stock sampler. The owner resets it before replacing
// the base state and when clearing the cache. A zero bias means no cached lookup.
struct GeometrySampler
{
    dx12::scene::SamplerState* state{};
    float cachedBias{};

    void Reset()
    {
        if (state) state->Release();
        state = nullptr;
        cachedBias = 0.f;
    }

    dx12::scene::SamplerState* Select(dx12::scene::Context* device, dx12::scene::SamplerState* base, float bias,
        void (*report)(const char*, long))
    {
        if (cachedBias != bias)
        {
            Reset();
            cachedBias = bias;
            D3D11_SAMPLER_DESC desc;
            base->GetDesc(&desc);
            // smp_base wraps both axes. Leave comparison, lookup and clamp states alone.
            if (desc.Filter == D3D11_FILTER_ANISOTROPIC &&
                desc.AddressU == D3D11_TEXTURE_ADDRESS_WRAP && desc.AddressV == D3D11_TEXTURE_ADDRESS_WRAP)
            {
                desc.MipLODBias = bias;
                const HRESULT code = device->CreateSamplerState(&desc, &state);
                if (FAILED(code)) report("geometry sampler", code);
            }
        }
        return state ? state : base;
    }
};

template<class Records, class Handles>
void ApplyGeometrySamplers(dx12::scene::Context* device, Records& records, const Handles& handles,
    dx12::scene::SamplerState** bound, float configured, void (*report)(const char*, long))
{
    const float bias = MaterialBias(configured, GeometryMipBias());
    if (bias == configured) return;
    for (size_t i = 0; i < handles.size(); ++i)
    {
        if (!bound[i]) continue;
        bound[i] = records[handles[i]].geometry.Select(device, bound[i], bias, report);
    }
}
}
