#pragma once
#include "Context.h"
#include "NullImageSlot.h"
#include "../ComparisonSwitch.h"
#include "Recorder.h"
#include "../Native/Layout.h"
#include <array>
#include <map>
#include <set>
#include <vector>

namespace dx12::scene
{
using Microsoft::WRL::ComPtr;
struct Stage
{
    ComPtr<Shader> shader;
    std::array<ComPtr<Buffer>, 14> constants;
    std::array<ComPtr<ShaderResourceView>, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> images;
    UINT imageCount{};
    // Constants change independently of image descriptors. Both tables live
    // in the current binding generation and the recording pins their resources.
    const native::StageTable* constantLayout{};
    D3D12_GPU_DESCRIPTOR_HANDLE constantTable{};
    // Packed in reflection order. The source buffers above remain indexed by register.
    D3D12_CONSTANT_BUFFER_VIEW_DESC constantViews[14]{};
    const native::StageTable* resourceLayout{};
    D3D12_GPU_DESCRIPTOR_HANDLE resourceTable{};
    bool changedImages{};
    void ImagesChanged(bool patch)
    {
        if (!patch) resourceLayout = nullptr;
        changedImages = resourceLayout != nullptr;
    }
    // Packed in reflection order. The recording pins each non-null CPU slot.
    const IUnknown* resourceLeases[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT]{};
    D3D12_CPU_DESCRIPTOR_HANDLE resourceViews[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT]{};
    // Tables live with the material. Sampler changes and heap rotation invalidate this handle.
    const native::StageTable* samplerLayout{};
    D3D12_GPU_DESCRIPTOR_HANDLE samplerTable{};
    std::array<ComPtr<SamplerState>, 16> samplers;
};
struct VertexStream
{
    ComPtr<Buffer> buffer;
    UINT stride{}, offset{};
};
struct StateBindings
{
    // These handles and the pipeline are pinned by the current recording.
    // They describe desired state only. GraphicsState tracks actual commands.
    struct Prepared
    {
        UINT64 targetGeneration{};
        UINT64 fixedState{};
        const native::Layout* material{};
        ID3D12PipelineState* pipeline{};
        D3D12_CPU_DESCRIPTOR_HANDLE targets[8]{}, depth{};
        ID3D12Resource* backing[8]{};
        ID3D12Resource* depthBacking{};
        bool writableDepth{};
    } prepared;
    Stage stages[6]; // D3D12 visibility index, zero for compute
    std::array<ComPtr<UnorderedAccessView>, 64> writes;
    UINT writeCount{};
    std::array<ComPtr<RenderTargetView>, 8> targets;
    UINT targetCount{};
    ComPtr<DepthStencilView> depth;
    ComPtr<BlendState> blend;
    ComPtr<RasterizerState> raster;
    ComPtr<DepthStencilState> depthState;
    ComPtr<InputLayout> layout;
    std::array<VertexStream, 32> vertices;
    UINT vertexCount{};
    ComPtr<Buffer> indices;
    DXGI_FORMAT indexFormat{};
    UINT indexOffset{}, stencil{}, mask = UINT_MAX;
    float factor[4]{1,1,1,1};
    D3D_PRIMITIVE_TOPOLOGY topology{};
    D3D12_PRIMITIVE_TOPOLOGY_TYPE topologyClass{};
    D3D12_VIEWPORT viewports[16]{};
    RECT scissors[16]{};
    UINT viewportCount{}, scissorCount{};

    // Only pipeline selection needs the formats of the prepared targets.
    struct TargetFormats
    {
        DXGI_SAMPLE_DESC samples{1,0};
        DXGI_FORMAT color[8]{}, depth{};
    } targetFormats;
};
struct Context::State
{
    explicit State(Recorder& owner) : rec(owner) {}
    Recorder& rec;
    bool reuseDrawState = true;
    bool reuseImageDescriptors = true;
    bool directConstants = false;
    bool shareTables = false;
    bool PatchImages() const { return reuseImageDescriptors && !compare::Disabled(compare::Images); }
    bool ReuseDraw() const { return reuseDrawState && !compare::Disabled(compare::Draw); }
    HRESULT fault = S_OK;
    const char* operation{};
    HRESULT Trace(HRESULT hr, const char* expression)
    {
        // Preserve the deepest failing call. Heap exhaustion may be retried
        // on the same list and must not obscure a later fatal operation.
        if (!operation && hr != HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER))
            operation = expression;
        return hr;
    }
    StateBindings current;
    using ShaderKey = std::array<UINT64, 6>;
    using PipelineKey = std::array<UINT64, 18>;
    struct Material
    {
        native::Layout layout;
        std::map<PipelineKey, ComPtr<ID3D12PipelineState>> graphics;
        decltype(graphics)::value_type* lastPipeline{};
        ComPtr<ID3D12PipelineState> compute;
        std::unique_ptr<Material> direct;
        std::vector<const native::StageTable*> keys;
    };
    bool CanUseDirect(const native::Layout& layout) const
    {
        for (const auto& table : layout.Tables())
        {
            if (!table.directBytes) continue;
            const auto& buffers = current.stages[table.stage].constants;
            const auto slot = table.slots.front().index;
            if (slot >= buffers.size() || !buffers[slot]) return false;
            D3D11_BUFFER_DESC desc{};
            buffers[slot]->GetDesc(&desc);
            if (desc.ByteWidth < table.directBytes) return false;
        }
        return true;
    }
    // Map nodes live until context destruction. Insertion preserves their addresses.
    std::map<ShaderKey, Material> materials;
    // Shader setters and ClearState invalidate this selection before replacing a stage.
    decltype(materials)::value_type* lastMaterial{};
    ComPtr<SamplerState> defaultSampler;
    ComPtr<ID3D12DescriptorHeap> scratch;
    D3D12_CPU_DESCRIPTOR_HANDLE scratchStart{};
    ComPtr<ID3D12DescriptorHeap> emptyTargets;
    D3D12_CPU_DESCRIPTOR_HANDLE emptyTarget[2]{};
    UINT stride{};
    UINT64 generation{};
    std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> handles;
    std::vector<D3D12_GPU_DESCRIPTOR_HANDLE> tables;
    std::map<std::vector<SIZE_T>, D3D12_GPU_DESCRIPTOR_HANDLE> samplerTables;
    std::vector<ComPtr<SamplerState>> retainedSamplers;
    std::vector<SIZE_T> samplerKey;
    struct TableLess
    {
        bool operator()(const native::StageTable*, const native::StageTable*) const;
    };
    // Non-owning identities. Material map nodes and their layouts stay fixed
    // for the context lifetime. Destroy this index before the material map.
    std::set<const native::StageTable*, TableLess> tableKeys;
    void Fail(HRESULT hr) { if (SUCCEEDED(fault) && FAILED(hr)) fault = hr; }
    // A draw whose graphics pipeline the driver refused: it is skipped and nothing faults (PreparePipeline).
    static constexpr HRESULT kSkipDraw = S_FALSE;
    void Unbind(View*);
    void SetImages(Stage&, UINT, UINT, ShaderResourceView* const*);
    HRESULT Select(bool compute, Material** result);
    HRESULT PrepareTargets();
    HRESULT PreparePipeline(Material&);
    void SetFixedState(GraphicsState&);
    HRESULT Graphics(Material&, bool indexed);
    HRESULT RefreshResources(Stage&, const native::StageTable&, const DepthStencilView*);
    bool ShareTablesFor(Material&);
    HRESULT Bind(const Material&, bool observeReuse);
    HRESULT Prepare(bool compute, bool indexed);

    std::array<NullImageSlot, 256> nullImages{};
    HRESULT NullImage(size_t ordinal, const native::Register&, D3D12_CPU_DESCRIPTOR_HANDLE);
};
}
