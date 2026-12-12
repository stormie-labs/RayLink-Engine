#pragma once

#include <d3d12.h>
#include <memory>
#include <chrono>

namespace dx12::native
{
    // Graphics, Compute and RecordDraw: render thread only. Root: any thread.
    // Initialize starts a new device lifetime, even for the same device, and ends the previous store worker.
    // Each successful lookup returns a COM reference. Keep it through GPU completion.
    class Pipelines
    {
    public:
        Pipelines();
        ~Pipelines();
        // store: this machine's file of pipelines from earlier runs, or null. With a store a background worker creates
        // its pipelines ahead of the frame and appends the ones the frame creates.
        HRESULT Initialize(ID3D12Device* device, const char* store = nullptr);
        HRESULT Graphics(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc, ID3D12PipelineState** out);
        HRESULT Compute(const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc, ID3D12PipelineState** out);
        // One root signature per serialized form, shared with the pipelines created ahead of time.
        HRESULT Root(const void* bytes, size_t size, ID3D12RootSignature** out);

        // Diagnostic only. Call after recording a nonempty scene draw with a cached PSO.
        void RecordDraw(ID3D12PipelineState* state, std::chrono::steady_clock::time_point start);

    private:
        struct Cache;
        std::unique_ptr<Cache> cache;
    };
}
