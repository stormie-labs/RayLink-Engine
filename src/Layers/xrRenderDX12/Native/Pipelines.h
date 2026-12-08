#pragma once

#include <d3d12.h>
#include <memory>

namespace dx12::native
{
    // Render thread only. Initialize starts a new device lifetime, even for the same device.
    // Each successful lookup returns a COM reference. Keep it through GPU completion.
    class Pipelines
    {
    public:
        Pipelines();
        ~Pipelines();
        HRESULT Initialize(ID3D12Device* device);
        HRESULT Graphics(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc, ID3D12PipelineState** out);
        HRESULT Compute(const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc, ID3D12PipelineState** out);

    private:
        struct Cache;
        std::unique_ptr<Cache> cache;
    };
}
