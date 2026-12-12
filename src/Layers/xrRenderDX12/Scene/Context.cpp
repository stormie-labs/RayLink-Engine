#include "ContextState.h"
#include "../PipelineTimings.h"
#include "../OpaqueWork.h"
#include <algorithm>
#include <cstring>
#include <new>

namespace dx12::scene
{
namespace
{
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
template<class T, size_t N>
HRESULT set(std::array<ComPtr<T>, N>& slots, UINT first, UINT count, T* const* values)
{
    if (first > N || count > N-first || (count && !values)) return E_INVALIDARG;
    for (UINT i = 0; i < count; ++i)
        if (slots[first+i].Get() != values[i]) slots[first+i] = values[i];
    return S_OK;
}
}

Context::Context(Recorder& owner) : Resources(owner), Programs(owner), Views(owner), Queries(owner),
    state(std::make_unique<State>(owner)) {}
Context::~Context() = default;

HRESULT Context::Initialize()
{
    auto& s = *state;
    auto* device = s.rec.Device();
    if (!device) return E_UNEXPECTED;
    char flag[2]{};
    s.shareTables = GetEnvironmentVariableA("RAYLINK_DX12_SHARED_TABLES", flag, 2) == 1 && flag[0] == '1';
    s.directConstants = GetEnvironmentVariableA("RAYLINK_DX12_DIRECT_CBV", flag, 2) == 1 && flag[0] == '1';
    s.reuseDrawState = !(GetEnvironmentVariableA("RAYLINK_DX12_NO_DRAW_REUSE", flag, 2) == 1 && flag[0] == '1');
    s.reuseImageDescriptors = !(GetEnvironmentVariableA("RAYLINK_DX12_NO_SRV_PATCH", flag, 2) == 1 && flag[0] == '1');
    D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, UINT(s.nullImages.size()),
        D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    HRESULT hr = device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(s.scratch.ReleaseAndGetAddressOf()));
    if (FAILED(hr)) return hr;
    // A repeated initialization replaces heaps and can change table sharing.
    // Rebuild desired targets and invalidate all stage handles on the next bind.
    s.current.prepared = {};
    s.generation = 0;
    s.scratchStart = s.scratch->GetCPUDescriptorHandleForHeapStart();
    s.nullImages.fill({});
    s.stride = device->GetDescriptorHandleIncrementSize(heap.Type);
    // A missing MRT slot still occupies its shader output index. A typed
    // null RTV discards writes without allocating a full-size scratch image.
    heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    heap.NumDescriptors = 2;
    hr = device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(s.emptyTargets.ReleaseAndGetAddressOf()));
    if (FAILED(hr)) return hr;
    auto handle = s.emptyTargets->GetCPUDescriptorHandleForHeapStart();
    for (UINT i = 0; i < 2; ++i)
    {
        D3D12_RENDER_TARGET_VIEW_DESC empty{};
        empty.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        empty.ViewDimension = i ? D3D12_RTV_DIMENSION_TEXTURE2DMS : D3D12_RTV_DIMENSION_TEXTURE2D;
        device->CreateRenderTargetView(nullptr, &empty, handle);
        s.emptyTarget[i] = handle;
        handle.ptr += device->GetDescriptorHandleIncrementSize(heap.Type);
    }
    D3D11_SAMPLER_DESC sampler{};
    sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler.MaxAnisotropy = 1;
    sampler.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sampler.MinLOD = -D3D12_FLOAT32_MAX;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    return CreateSamplerState(&sampler, s.defaultSampler.ReleaseAndGetAddressOf());
}

const char* Context::FailedOperation() const
{
    return FAILED(state->fault) && state->operation ? state->operation : "scene recording";
}
HRESULT Context::Status() const { return state->fault; }
HRESULT Context::GetDeviceRemovedReason() const { return state->rec.Device()->GetDeviceRemovedReason(); }
void Context::RSGetViewports(UINT* count, D3D11_VIEWPORT* views)
{
    if (!count) return state->Fail(E_INVALIDARG);
    const auto& c = state->current;
    if (views)
        for (UINT i = 0; i < *count; ++i)
        {
            if (i >= c.viewportCount) { views[i] = {}; continue; }
            const auto& v = c.viewports[i];
            views[i] = {v.TopLeftX,v.TopLeftY,v.Width,v.Height,v.MinDepth,v.MaxDepth};
        }
    *count = c.viewportCount;
}
void Context::ClearState()
{
    state->lastMaterial = nullptr;
    state->current = {};
}
void Context::Flush() { state->Fail(state->rec.Submit(false)); }
void Context::IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY topology)
{
    auto& c = state->current;
    if (c.topology == topology) return;
    // The command list needs the exact topology. A PSO only selects its class.
    const auto type = topologyType(topology);
    if (c.topologyClass != type) c.prepared.pipeline = nullptr;
    c.topologyClass = type;
    c.topology = topology;
    c.prepared.fixedState = 0;
}
bool Context::CanUsePositionOnlyMesh() const
{
    const auto& stages = state->current.stages;
    const auto* vertex = static_cast<const VertexShader*>(stages[D3D12_SHADER_VISIBILITY_VERTEX].shader.Get());
    return vertex && vertex->AcceptsPositionOnlyMesh() &&
        !stages[D3D12_SHADER_VISIBILITY_HULL].shader && !stages[D3D12_SHADER_VISIBILITY_DOMAIN].shader;
}

void Context::IASetInputLayout(InputLayout* value)
{
    auto& c = state->current;
    if (c.layout.Get() != value) c.prepared.pipeline = nullptr;
    c.layout = value;
}
void Context::IASetIndexBuffer(Buffer* value, DXGI_FORMAT format, UINT offset)
{
    state->current.indices = value;
    state->current.indexFormat = format;
    state->current.indexOffset = offset;
}
void Context::IASetVertexBuffers(UINT first, UINT count, Buffer* const* values, const UINT* strides, const UINT* offsets)
{
    auto& slots = state->current.vertices;
    if (first > slots.size() || count > slots.size()-first || (count && !values))
        return state->Fail(E_INVALIDARG);
    for (UINT i = 0; i < count; ++i)
        slots[first+i] = {values[i], strides ? strides[i] : 0, offsets ? offsets[i] : 0};
    auto& active = state->current.vertexCount;
    if (count && first + count > active) active = first + count;
    while (active && !slots[active-1].buffer) --active;
}

void Context::RSSetState(RasterizerState* value)
{
    auto& c = state->current;
    if (c.raster.Get() != value)
    {
        c.prepared.pipeline = nullptr;
        c.prepared.fixedState = 0;
    }
    c.raster = value;
}
void Context::RSSetViewports(UINT count, const D3D11_VIEWPORT* views)
{
    auto& c = state->current;
    if (count > ARRAYSIZE(c.viewports) || (count && !views)) return state->Fail(E_INVALIDARG);
    c.viewportCount = count;
    c.prepared.fixedState = 0;
    for (UINT i = 0; i < count; ++i)
    {
        const auto& v = views[i];
        c.viewports[i] = {v.TopLeftX,v.TopLeftY,v.Width,v.Height,v.MinDepth,v.MaxDepth};
    }
}
void Context::RSSetScissorRects(UINT count, const RECT* rects)
{
    auto& c = state->current;
    if (count > ARRAYSIZE(c.scissors) || (count && !rects)) return state->Fail(E_INVALIDARG);
    c.scissorCount = count;
    c.prepared.fixedState = 0;
    if (count) std::copy_n(rects, count, c.scissors);
}

void Context::OMSetBlendState(BlendState* value, const float* factor, UINT mask)
{
    auto& c = state->current;
    if (c.blend.Get() != value || c.mask != mask) c.prepared.pipeline = nullptr;
    c.blend = value;
    c.mask = mask;
    static constexpr float white[4] = {1,1,1,1};
    if (!factor) factor = white;
    if (std::memcmp(c.factor, factor, sizeof(c.factor)))
    {
        std::memcpy(c.factor, factor, sizeof(c.factor));
        c.prepared.fixedState = 0;
    }
}
void Context::OMSetDepthStencilState(DepthStencilState* value, UINT ref)
{
    if (state->current.depthState.Get() != value) state->current.prepared.pipeline = nullptr;
    state->current.depthState = value;
    if (state->current.stencil != ref) state->current.prepared.fixedState = 0;
    state->current.stencil = ref;
}

void Context::State::Unbind(View* output)
{
    if (!output) return;
    for (auto& stage : current.stages)
    {
        for (UINT i = 0; i < stage.imageCount; ++i)
        {
            auto& image = stage.images[i];
            if (image && output->ConflictsWithRead(*image.Get()))
            {
                image.Reset();
                stage.ImagesChanged(PatchImages());
            }
        }
        while (stage.imageCount && !stage.images[stage.imageCount-1]) --stage.imageCount;
    }
}

void Context::State::SetImages(Stage& stage, UINT first, UINT count, ShaderResourceView* const* values)
{
    if (first > stage.images.size() || count > stage.images.size()-first || (count && !values))
        return Fail(E_INVALIDARG);
    auto conflicts = [&](const ShaderResourceView& image)
    {
        if (current.depth && current.depth->ConflictsWithRead(image)) return true;
        for (const auto& target : current.targets)
            if (target && target->ConflictsWithRead(image)) return true;
        for (UINT i = 0; i < current.writeCount; ++i)
            if (current.writes[i] && current.writes[i]->ConflictsWithRead(image)) return true;
        return false;
    };
    for (UINT i = 0; i < count; ++i)
    {
        auto& slot = stage.images[first+i];
        auto* image = values[i];
        if (slot.Get() == image) continue;
        stage.ImagesChanged(PatchImages());
        slot = image && conflicts(*image) ? nullptr : image;
        if (slot && first+i >= stage.imageCount) stage.imageCount = first+i+1;
    }
    while (stage.imageCount && !stage.images[stage.imageCount-1]) --stage.imageCount;
}
void Context::OMSetRenderTargets(UINT count, RenderTargetView* const* targets, DepthStencilView* depth)
{
    auto& c = state->current;
    if (count > c.targets.size() || (count && !targets)) return state->Fail(E_INVALIDARG);
    c.targetCount = 0;
    for (UINT i = 0; i < c.targets.size(); ++i)
    {
        auto* next = i < count ? targets[i] : nullptr;
        if (next) c.targetCount = i + 1;
        if (c.targets[i].Get() == next) continue;
        c.prepared.targetGeneration = 0;
        state->Unbind(next);
        c.targets[i] = next;
    }
    if (c.depth.Get() != depth)
    {
        c.prepared.targetGeneration = 0;
        state->Unbind(depth);
    }
    c.depth = depth;
}
void Context::OMGetRenderTargets(UINT count, RenderTargetView** targets, DepthStencilView** depth)
{
    auto& c = state->current;
    if (count > c.targets.size()) return state->Fail(E_INVALIDARG);
    if (targets)
        for (UINT i = 0; i < count; ++i) c.targets[i].CopyTo(targets+i);
    if (depth) c.depth.CopyTo(depth);
}
void Context::CSSetUnorderedAccessViews(UINT first, UINT count, UnorderedAccessView* const* views, const UINT* initial)
{
    auto& c = state->current;
    if (first > c.writes.size() || count > c.writes.size()-first || (count && !views))
        return state->Fail(E_INVALIDARG);
    for (UINT i = 0; i < count; ++i)
    {
        if (views[i] && initial && initial[i] != UINT_MAX)
        {
            D3D11_UNORDERED_ACCESS_VIEW_DESC d{};
            views[i]->GetDesc(&d);
            if (d.ViewDimension == D3D11_UAV_DIMENSION_BUFFER &&
                (d.Buffer.Flags & (D3D11_BUFFER_UAV_FLAG_APPEND | D3D11_BUFFER_UAV_FLAG_COUNTER)))
                return state->Fail(E_NOTIMPL);
        }
        auto& slot = c.writes[first+i];
        if (slot.Get() == views[i]) continue;
        state->Unbind(views[i]);
        slot = views[i];
        if (slot && first+i >= c.writeCount) c.writeCount = first+i+1;
        while (c.writeCount && !c.writes[c.writeCount-1]) --c.writeCount;
    }
}

void Context::ClearRenderTargetView(RenderTargetView* view, const float* color)
{
    if (!view || !color) return state->Fail(E_INVALIDARG);
    auto& rec = state->rec;
    D3D12_CPU_DESCRIPTOR_HANDLE handle{};
    HRESULT hr = rec.Begin();
    if (SUCCEEDED(hr)) hr = view->Transition(rec, D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (SUCCEEDED(hr)) hr = view->Handle(rec, &handle);
    if (FAILED(hr)) return state->Fail(hr);
    rec.List()->ClearRenderTargetView(handle, color, 0, nullptr);
}
void Context::ClearDepthStencilView(DepthStencilView* view, UINT flags, float depth, UINT8 stencil)
{
    if (!view) return state->Fail(E_INVALIDARG);
    D3D11_DEPTH_STENCIL_VIEW_DESC desc{};
    view->GetDesc(&desc);
    if (((flags & D3D11_CLEAR_DEPTH) && (desc.Flags & D3D11_DSV_READ_ONLY_DEPTH)) ||
        ((flags & D3D11_CLEAR_STENCIL) && (desc.Flags & D3D11_DSV_READ_ONLY_STENCIL)))
        return state->Fail(E_INVALIDARG);
    auto& rec = state->rec;
    D3D12_CPU_DESCRIPTOR_HANDLE handle{};
    HRESULT hr = rec.Begin();
    if (SUCCEEDED(hr)) hr = view->Transition(rec, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    if (SUCCEEDED(hr)) hr = view->Handle(rec, &handle);
    if (FAILED(hr)) return state->Fail(hr);
    rec.List()->ClearDepthStencilView(handle, static_cast<D3D12_CLEAR_FLAGS>(flags), depth, stencil, 0, nullptr);
}

#define STAGE(prefix, type, slot) \
void Context::prefix##SetShader(type##Shader* shader, void*, UINT count) \
{ \
    if (count) return state->Fail(E_INVALIDARG); \
    auto& previous = state->current.stages[slot].shader; \
    if (previous.Get() == shader) return; \
    state->lastMaterial = nullptr; \
    previous = shader; \
} \
void Context::prefix##SetConstantBuffers(UINT first, UINT count, Buffer* const* values) \
{ state->Fail(set(state->current.stages[slot].constants, first, count, values)); } \
void Context::prefix##SetShaderResources(UINT first, UINT count, ShaderResourceView* const* values) \
{ state->SetImages(state->current.stages[slot], first, count, values); } \
void Context::prefix##SetSamplers(UINT first, UINT count, SamplerState* const* values) \
{ auto& stage = state->current.stages[slot]; stage.samplerLayout = nullptr; state->Fail(set(stage.samplers, first, count, values)); }
STAGE(VS, Vertex, D3D12_SHADER_VISIBILITY_VERTEX)
STAGE(HS, Hull, D3D12_SHADER_VISIBILITY_HULL)
STAGE(DS, Domain, D3D12_SHADER_VISIBILITY_DOMAIN)
STAGE(GS, Geometry, D3D12_SHADER_VISIBILITY_GEOMETRY)
STAGE(PS, Pixel, D3D12_SHADER_VISIBILITY_PIXEL)
STAGE(CS, Compute, D3D12_SHADER_VISIBILITY_ALL)
#undef STAGE

void Context::Draw(UINT count, UINT first)
{
    const auto start = pipeline_time::Start();
    const HRESULT prepared = state->Prepare(false, false);
    state->Fail(prepared);
    if (FAILED(Status()) || prepared == State::kSkipDraw) return;
    state->rec.List()->DrawInstanced(count, 1, first, 0);
    if (opaque::active) ++opaque::current.drawCommands;
    if (pipeline_time::enabled && count)
        state->rec.Pipelines().RecordDraw(state->current.prepared.pipeline, start);
}
void Context::DrawIndexed(UINT count, UINT first, INT base, UINT instances)
{
    const auto start = pipeline_time::Start();
    const HRESULT prepared = state->Prepare(false, true);
    state->Fail(prepared);
    if (FAILED(Status()) || prepared == State::kSkipDraw) return;
    state->rec.List()->DrawIndexedInstanced(count, instances, first, base, 0);
    if (opaque::active) ++opaque::current.drawCommands;
    if (pipeline_time::enabled && count && instances)
        state->rec.Pipelines().RecordDraw(state->current.prepared.pipeline, start);
}
void Context::Dispatch(UINT x, UINT y, UINT z)
{
    state->Fail(state->Prepare(true, false));
    if (FAILED(Status())) return;
    state->rec.List()->Dispatch(x,y,z);
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    state->rec.Frames().Barrier(barrier);
}
}
