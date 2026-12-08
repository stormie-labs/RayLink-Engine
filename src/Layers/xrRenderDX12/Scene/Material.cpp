#include "ContextState.h"
#include <algorithm>
#include <new>

namespace dx12::scene
{
#define MATERIAL_TRY(expr) do { const HRESULT result_ = (expr); if (FAILED(result_)) return Trace(result_, #expr); } while (false)
namespace
{
UINT64 streamSize(const Buffer* buffer)
{
    D3D11_BUFFER_DESC desc{};
    buffer->GetDesc(&desc);
    // Constant-capable streams can have padding beyond the logical byte width.
    return (desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER) ? buffer->Native()->GetDesc().Width : desc.ByteWidth;
}

D3D12_PRIMITIVE_TOPOLOGY_TYPE topologyType(D3D_PRIMITIVE_TOPOLOGY topology)
{
    if (topology >= D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST &&
        topology <= D3D_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST)
        return D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
    switch (topology)
    {
    case D3D_PRIMITIVE_TOPOLOGY_POINTLIST: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
    case D3D_PRIMITIVE_TOPOLOGY_LINELIST:
    case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP:
    case D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ:
    case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
    case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST:
    case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP:
    case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ:
    case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    default: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_UNDEFINED;
    }
}
void defaults(D3D12_GRAPHICS_PIPELINE_STATE_DESC& d)
{
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
    d.RasterizerState.DepthClipEnable = TRUE;
    auto& z = d.DepthStencilState;
    z.DepthEnable = TRUE;
    z.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    z.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    z.StencilReadMask = z.StencilWriteMask = 0xff;
    z.FrontFace = z.BackFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
        D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
    for (auto& b : d.BlendState.RenderTarget)
    {
        b.SrcBlend = b.SrcBlendAlpha = D3D12_BLEND_ONE;
        b.DestBlend = b.DestBlendAlpha = D3D12_BLEND_ZERO;
        b.BlendOp = b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        b.LogicOp = D3D12_LOGIC_OP_NOOP;
        b.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    }
}
}

HRESULT Context::State::Select(bool compute, Material** result)
{
    if (reuseDrawState && lastMaterial && lastMaterial->second.layout.IsCompute() == compute)
    {
        *result = &lastMaterial->second;
        return S_OK;
    }
    ShaderKey key{};
    for (UINT i = compute ? 0u : 1u; i < (compute ? 1u : 6u); ++i)
    {
        const auto& shader = current.stages[i].shader;
        if (!shader) continue;
        key[i] = shader->Id();
    }
    if (!key[compute ? 0 : D3D12_SHADER_VISIBILITY_VERTEX]) return E_INVALIDARG;
    if (lastMaterial && lastMaterial->first == key)
    {
        *result = &lastMaterial->second;
        return S_OK;
    }
    auto found = materials.find(key);
    if (found == materials.end())
    {
        D3D12_SHADER_BYTECODE shaders[6]{};
        UINT count = 0;
        for (UINT i = 0; i < ARRAYSIZE(shaders); ++i)
            if (key[i]) shaders[count++] = current.stages[i].shader->Bytes();
        Material material;
        MATERIAL_TRY(material.layout.Create(rec.Device(), shaders, count, native::Layout::Packing::SeparateConstants));
        if (compute)
        {
            D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
            d.pRootSignature = material.layout.Root();
            d.CS = shaders[0];
            MATERIAL_TRY(rec.Pipelines().Compute(d, &material.compute));
        }
        found = materials.emplace(key, std::move(material)).first;
    }
    lastMaterial = &*found;
    *result = &found->second;
    return S_OK;
}

HRESULT Context::State::PreparePipeline(Material& material)
{
    auto& c = current;
    auto& prepared = c.prepared;
    prepared = {};
    const auto topology = topologyType(c.topology);
    DXGI_SAMPLE_DESC samples{1,0};
    DXGI_FORMAT formats[8]{}, depthFormat{};
    const UINT targetCount = c.targetCount;
    auto& targets = prepared.targets;
    for (UINT i = 0; i < targetCount; ++i)
    {
        auto& target = c.targets[i];
        if (!target) continue;
        D3D11_RENDER_TARGET_VIEW_DESC view{};
        target->GetDesc(&view);
        formats[i] = view.Format;
        samples = static_cast<Image*>(target->Target())->Surface().Description().SampleDesc;
        prepared.backing[i] = target->Target()->Native();
        MATERIAL_TRY(target->Handle(rec, &targets[i]));
    }
    if (c.depth)
    {
        D3D11_DEPTH_STENCIL_VIEW_DESC view{};
        c.depth->GetDesc(&view);
        depthFormat = view.Format;
        samples = static_cast<Image*>(c.depth->Target())->Surface().Description().SampleDesc;
        prepared.depthBacking = c.depth->Target()->Native();
        MATERIAL_TRY(c.depth->Handle(rec, &prepared.depth));
    }
    PipelineKey key{c.layout ? c.layout->Id() : 0, c.raster ? c.raster->Id() : 0,
        c.blend ? c.blend->Id() : 0, c.depthState ? c.depthState->Id() : 0,
        c.mask, UINT(topology), samples.Count, samples.Quality, UINT(depthFormat)};
    for (UINT i = 0; i < targetCount; ++i)
    {
        if (!targets[i].ptr)
        {
            // Real views retain their descriptor leases in Handle(). Pin the
            // null RTV heap too, so its handles cannot be recycled on this list.
            MATERIAL_TRY(rec.Frames().KeepAlive(emptyTargets.Get()));
            targets[i] = emptyTarget[samples.Count > 1];
            formats[i] = DXGI_FORMAT_R8G8B8A8_UNORM;
        }
        key[9+i] = formats[i];
    }
    auto& cached = material.lastPipeline;
    if (!cached || cached->first != key)
    {
        auto found = material.graphics.find(key);
        cached = found == material.graphics.end() ? nullptr : &*found;
    }
    if (!cached)
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = material.layout.Root();
        desc.SampleMask = c.mask;
        desc.SampleDesc = samples;
        desc.PrimitiveTopologyType = topology;
        desc.NumRenderTargets = targetCount;
        desc.DSVFormat = depthFormat;
        std::copy_n(formats, targetCount, desc.RTVFormats);
        defaults(desc);
        if (c.layout) desc.InputLayout = c.layout->Layout();
        if (c.raster) desc.RasterizerState = c.raster->Native();
        if (c.blend) desc.BlendState = c.blend->Native();
        if (c.depthState) desc.DepthStencilState = c.depthState->Native();
        if (!c.depth) desc.DepthStencilState.DepthEnable = desc.DepthStencilState.StencilEnable = FALSE;
        auto bytes = [&](D3D12_SHADER_VISIBILITY stage)
        {
            const auto& shader = c.stages[stage].shader;
            return shader ? shader->Bytes() : D3D12_SHADER_BYTECODE{};
        };
        desc.VS = bytes(D3D12_SHADER_VISIBILITY_VERTEX);
        desc.HS = bytes(D3D12_SHADER_VISIBILITY_HULL);
        desc.DS = bytes(D3D12_SHADER_VISIBILITY_DOMAIN);
        desc.GS = bytes(D3D12_SHADER_VISIBILITY_GEOMETRY);
        desc.PS = bytes(D3D12_SHADER_VISIBILITY_PIXEL);
        ComPtr<ID3D12PipelineState> pso;
        MATERIAL_TRY(rec.Pipelines().Graphics(desc, &pso));
        cached = &*material.graphics.emplace(key, std::move(pso)).first;
    }
    MATERIAL_TRY(rec.Frames().KeepAlive(cached->second.Get()));
    prepared.pipeline = cached->second.Get();
    prepared.material = &material.layout;
    prepared.generation = rec.Generation();
    return S_OK;
}

HRESULT Context::State::Graphics(Material& material, bool indexed)
{
    auto& c = current;
    auto& prepared = c.prepared;
    bool reuse = prepared.generation == rec.Generation() && prepared.material == &material.layout;
    // Copies, other contexts and external recording can change resource states
    // even when every desired view and pipeline setting is unchanged.
    for (UINT i = 0; i < c.targetCount; ++i)
    {
        auto& target = c.targets[i];
        if (!target) continue;
        MATERIAL_TRY(target->Transition(rec, D3D12_RESOURCE_STATE_RENDER_TARGET));
        reuse = reuse && target->Target()->Native() == prepared.backing[i];
    }
    if (c.depth)
    {
        // The view applies read-only flags per depth/stencil plane.
        MATERIAL_TRY(c.depth->Transition(rec, D3D12_RESOURCE_STATE_DEPTH_WRITE));
        reuse = reuse && c.depth->Target()->Native() == prepared.depthBacking;
    }
    if (!reuse)
        MATERIAL_TRY(PreparePipeline(material));

    auto* list = rec.List();
    auto& bound = rec.GraphicsForDraw();
    if (bound.pipeline != prepared.pipeline)
    {
        bound.pipeline = prepared.pipeline;
        list->SetPipelineState(bound.pipeline);
    }
    if (bound.root != material.layout.Root())
    {
        bound.validTables = 0;
        bound.root = material.layout.Root();
        list->SetGraphicsRootSignature(bound.root);
    }
    // PreparePipeline clears the stamp on any pipeline or backing change.
    // A different context replaces the list stamp, even if it shares this PSO.
    if (!reuseDrawState || !prepared.fixedState || prepared.fixedState != bound.fixedState)
        SetFixedState(bound);

    D3D12_VERTEX_BUFFER_VIEW streams[32];
    const UINT count = c.vertexCount;
    for (UINT i = 0; i < count; ++i)
    {
        const auto& stream = c.vertices[i];
        if (!stream.buffer)
        {
            streams[i] = {};
            continue;
        }
        MATERIAL_TRY(stream.buffer->Transition(rec, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER));
        auto* buffer = stream.buffer->Native();
        const auto size = streamSize(stream.buffer.Get());
        if (stream.offset > size || size > UINT_MAX) return E_INVALIDARG;
        streams[i] = {buffer->GetGPUVirtualAddress()+stream.offset, UINT(size)-stream.offset, stream.stride};
    }
    // IA only replaces the supplied slots. Clear the previous tail, including
    // every unknown slot after external recording invalidates the saved count.
    const UINT previous = bound.vertices.count;
    if (bound.vertices.Changed(streams, count))
    {
        const UINT span = previous == UINT_MAX ? UINT(ARRAYSIZE(streams)) : (std::max)(previous, count);
        std::fill(streams + count, streams + span, D3D12_VERTEX_BUFFER_VIEW{});
        list->IASetVertexBuffers(0, span, streams);
    }
    if (indexed)
    {
        if (!c.indices) return E_INVALIDARG;
        MATERIAL_TRY(c.indices->Transition(rec, D3D12_RESOURCE_STATE_INDEX_BUFFER));
        auto* buffer = c.indices->Native();
        const auto size = streamSize(c.indices.Get());
        if (c.indexOffset > size || size > UINT_MAX) return E_INVALIDARG;
        const D3D12_INDEX_BUFFER_VIEW indices{buffer->GetGPUVirtualAddress()+c.indexOffset,
            UINT(size)-c.indexOffset,c.indexFormat};
        if (bound.indices.Changed(&indices)) list->IASetIndexBuffer(&indices);
    }
    return S_OK;
}

void Context::State::SetFixedState(GraphicsState& bound)
{
    auto& c = current;
    auto& prepared = c.prepared;
    auto* list = rec.List();
    if (bound.targets.Changed(prepared.targets, c.targetCount) || bound.depth.ptr != prepared.depth.ptr)
    {
        bound.depth = prepared.depth;
        list->OMSetRenderTargets(c.targetCount, prepared.targets, FALSE, c.depth ? &prepared.depth : nullptr);
    }
    if (bound.stencil.Changed(&c.stencil)) list->OMSetStencilRef(c.stencil);
    if (bound.blend.Changed(c.factor, 4)) list->OMSetBlendFactor(c.factor);
    if (bound.viewports.Changed(c.viewports, c.viewportCount)) list->RSSetViewports(c.viewportCount, c.viewports);
    D3D11_RASTERIZER_DESC raster{};
    if (c.raster) c.raster->GetDesc(&raster);
    if (raster.ScissorEnable)
    {
        if (bound.scissors.Changed(c.scissors, c.scissorCount)) list->RSSetScissorRects(c.scissorCount, c.scissors);
    }
    else
    {
        RECT full[16]{};
        for (UINT i = 0; i < c.viewportCount; ++i) full[i] = {0,0,LONG_MAX,LONG_MAX};
        if (bound.scissors.Changed(full, c.viewportCount)) list->RSSetScissorRects(c.viewportCount, full);
    }
    if (bound.topology.Changed(&c.topology)) list->IASetPrimitiveTopology(c.topology);
    prepared.fixedState = bound.fixedState = rec.NextFixedState();
}

HRESULT Context::State::Prepare(bool compute, bool indexed)
try
{
    if (FAILED(fault)) return fault;
    if (!scratch) return E_UNEXPECTED;
    Material* material{};
    MATERIAL_TRY(Select(compute, &material));
    MATERIAL_TRY(rec.Begin());
    if (compute)
    {
        MATERIAL_TRY(rec.Frames().KeepAlive(material->compute.Get()));
        rec.GraphicsForDraw().pipeline = nullptr;
        rec.List()->SetPipelineState(material->compute.Get());
        rec.List()->SetComputeRootSignature(material->layout.Root());
    }
    else MATERIAL_TRY(Graphics(*material, indexed));
    const HRESULT hr = Bind(material->layout);
    if (hr != HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER)) return hr;
    // An occlusion query can span this draw. Stay on the same list and rebuild
    // every descriptor table once, including tables copied before exhaustion.
    MATERIAL_TRY(rec.RotateBindings());
    return Bind(material->layout);
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
#undef MATERIAL_TRY
}
