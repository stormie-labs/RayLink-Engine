#include "Draw.h"
#include "Bindings.h"
#include "Frames.h"
#include "Pipelines.h"

namespace dx12::native
{
HRESULT Draw::Prepare(Pipelines& cache, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc)
{
    if (!desc.pRootSignature || desc.NumRenderTargets > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT)
        return E_INVALIDARG;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> next;
    const HRESULT hr = cache.Graphics(desc, &next);
    if (FAILED(hr)) return hr;
    pipeline.Swap(next);
    root = desc.pRootSignature;
    targetCount = desc.NumRenderTargets;
    return S_OK;
}

HRESULT Draw::Record(Frames& frames, const Bindings& bindings, const IndexedDraw& d) const
{
    auto* list = frames.List();
    if (!list || !pipeline) return E_UNEXPECTED;
    const UINT stride = d.indices.Format == DXGI_FORMAT_R16_UINT ? 2u :
        d.indices.Format == DXGI_FORMAT_R32_UINT ? 4u : 0u;
    if (!stride || !d.indices.BufferLocation || d.indices.BufferLocation % stride ||
        UINT64(d.firstIndex) + d.indexCount > d.indices.SizeInBytes / stride ||
        d.firstVertexSlot > UINT(D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT) ||
        d.vertexCount > D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT - d.firstVertexSlot ||
        d.targetCount != targetCount || (d.targetCount && !d.targets) ||
        (d.vertexCount && !d.vertices) || (d.tableCount && !d.tables) ||
        (d.constantCount && !d.constants) || (d.cbvCount && !d.cbvs) ||
        (d.resourceCount && !d.resources) || (d.depth && !d.depth->ptr))
        return E_INVALIDARG;
    for (UINT i = 0; i < d.targetCount; ++i)
        if (!d.targets[i].ptr) return E_INVALIDARG;
    for (UINT i = 0; i < d.tableCount; ++i)
        if (!d.tables[i].handle.ptr) return E_INVALIDARG;
    for (UINT i = 0; i < d.constantCount; ++i)
        if (!d.constants[i].values || !d.constants[i].count) return E_INVALIDARG;
    for (UINT i = 0; i < d.cbvCount; ++i)
        if (!d.cbvs[i].address || d.cbvs[i].address % D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT)
            return E_INVALIDARG;

    // Retain everything before emitting commands, including when a pass is replaced
    // while its previous pipeline is still in flight.
    HRESULT hr = frames.KeepAlive(pipeline.Get());
    if (FAILED(hr)) return hr;
    hr = frames.KeepAlive(root.Get());
    if (FAILED(hr)) return hr;
    for (UINT i = 0; i < d.resourceCount; ++i)
    {
        hr = frames.KeepAlive(d.resources[i]);
        if (FAILED(hr)) return hr;
    }
    hr = bindings.Bind(list);
    if (FAILED(hr)) return hr;
    list->SetPipelineState(pipeline.Get());
    list->SetGraphicsRootSignature(root.Get());
    for (UINT i = 0; i < d.tableCount; ++i)
        list->SetGraphicsRootDescriptorTable(d.tables[i].slot, d.tables[i].handle);
    for (UINT i = 0; i < d.constantCount; ++i)
    {
        const auto& c = d.constants[i];
        list->SetGraphicsRoot32BitConstants(c.slot, c.count, c.values, c.offset);
    }
    for (UINT i = 0; i < d.cbvCount; ++i)
        list->SetGraphicsRootConstantBufferView(d.cbvs[i].slot, d.cbvs[i].address);

    list->RSSetViewports(1, &d.viewport);
    list->RSSetScissorRects(1, &d.scissor);
    list->OMSetRenderTargets(d.targetCount, d.targets, FALSE, d.depth);
    list->OMSetStencilRef(d.stencilRef);
    list->OMSetBlendFactor(d.blendFactor);
    list->IASetPrimitiveTopology(d.topology);
    if (d.vertexCount) list->IASetVertexBuffers(d.firstVertexSlot, d.vertexCount, d.vertices);
    list->IASetIndexBuffer(&d.indices);
    list->DrawIndexedInstanced(d.indexCount, d.instanceCount, d.firstIndex, d.baseVertex, d.firstInstance);
    return S_OK;
}
}
