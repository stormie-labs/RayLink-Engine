#pragma once
#include <d3d12.h>
#include <wrl/client.h>

namespace dx12::native
{
class Bindings;
class Frames;
class Pipelines;

struct RootTable { UINT slot; D3D12_GPU_DESCRIPTOR_HANDLE handle; };
struct RootConstants { UINT slot, offset, count; const void* values; };
struct RootCBV { UINT slot; D3D12_GPU_VIRTUAL_ADDRESS address; };

struct IndexedDraw
{
    D3D12_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    UINT firstVertexSlot{}, vertexCount{}; // Number of vertex buffer views.
    const D3D12_VERTEX_BUFFER_VIEW* vertices{};
    D3D12_INDEX_BUFFER_VIEW indices{};
    UINT indexCount{}, instanceCount{1}, firstIndex{};
    INT baseVertex{};
    UINT firstInstance{};

    D3D12_VIEWPORT viewport{};
    D3D12_RECT scissor{};
    const D3D12_CPU_DESCRIPTOR_HANDLE* targets{};
    UINT targetCount{};
    const D3D12_CPU_DESCRIPTOR_HANDLE* depth{};
    UINT stencilRef{};
    float blendFactor[4]{1, 1, 1, 1};

    const RootTable* tables{};
    UINT tableCount{};
    const RootConstants* constants{};
    UINT constantCount{};
    const RootCBV* cbvs{};
    UINT cbvCount{};

    // Include all backing objects outside the slot's Bindings (targets, textures,
    // external buffers). GPU addresses and descriptor handles do not own resources.
    IUnknown* const* resources{};
    UINT resourceCount{};
};

class Draw
{
public:
    // Prepare once per material/pass. Record never reads the original PSO description.
    HRESULT Prepare(Pipelines&, const D3D12_GRAPHICS_PIPELINE_STATE_DESC&);
    // Caller transitions textures, supplies all root arguments and keeps the slot's
    // Bindings intact through its fence. Input arrays are consumed synchronously.
    HRESULT Record(Frames&, const Bindings&, const IndexedDraw&) const;

private:
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    UINT targetCount{};
};
}
