#include "Layout.h"
#include "Pipelines.h"
#include "../PipelineTimings.h"
#include <d3dcompiler.h>
#include <utility>

namespace dx12::native
{
using Microsoft::WRL::ComPtr;
namespace
{
bool visibility(UINT version, D3D12_SHADER_VISIBILITY& stage)
{
    switch (D3D12_SHVER_GET_TYPE(version))
    {
    case D3D12_SHVER_VERTEX_SHADER: stage = D3D12_SHADER_VISIBILITY_VERTEX; break;
    case D3D12_SHVER_HULL_SHADER: stage = D3D12_SHADER_VISIBILITY_HULL; break;
    case D3D12_SHVER_DOMAIN_SHADER: stage = D3D12_SHADER_VISIBILITY_DOMAIN; break;
    case D3D12_SHVER_GEOMETRY_SHADER: stage = D3D12_SHADER_VISIBILITY_GEOMETRY; break;
    case D3D12_SHVER_PIXEL_SHADER: stage = D3D12_SHADER_VISIBILITY_PIXEL; break;
    case D3D12_SHVER_COMPUTE_SHADER: stage = D3D12_SHADER_VISIBILITY_ALL; break;
    default: return false;
    }
    return true;
}
bool kind(D3D_SHADER_INPUT_TYPE input, D3D12_DESCRIPTOR_RANGE_TYPE& type)
{
    switch (input)
    {
    case D3D_SIT_CBUFFER: type = D3D12_DESCRIPTOR_RANGE_TYPE_CBV; break;
    case D3D_SIT_SAMPLER: type = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER; break;
    case D3D_SIT_TBUFFER:
    case D3D_SIT_TEXTURE:
    case D3D_SIT_STRUCTURED:
    case D3D_SIT_BYTEADDRESS: type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; break;
    case D3D_SIT_UAV_RWTYPED:
    case D3D_SIT_UAV_RWSTRUCTURED:
    case D3D_SIT_UAV_RWBYTEADDRESS:
    case D3D_SIT_UAV_APPEND_STRUCTURED:
    case D3D_SIT_UAV_CONSUME_STRUCTURED:
    case D3D_SIT_UAV_RWSTRUCTURED_WITH_COUNTER: type = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; break;
    default: return false;
    }
    return true;
}
}

ShaderBindings::ShaderBindings(ID3D12ShaderReflection& info, const D3D12_SHADER_DESC& desc)
{
    if (!visibility(desc.Version, stage)) return;
    const char* soleConstant = nullptr;
    bool seenConstant = false;
    bindings.reserve(desc.BoundResources);
    for (UINT j = 0; j < desc.BoundResources; ++j)
    {
        D3D12_SHADER_INPUT_BIND_DESC binding{};
        status = info.GetResourceBindingDesc(j, &binding);
        if (FAILED(status)) return;
        bindings.push_back({binding.Type, binding.BindCount, binding.BindPoint, binding.Space,
            binding.Dimension, binding.ReturnType, binding.Type == D3D_SIT_STRUCTURED ? binding.NumSamples : 0});
        if (binding.Type == D3D_SIT_CBUFFER)
        {
            soleConstant = !seenConstant && binding.BindCount == 1 && !binding.Space ? binding.Name : nullptr;
            seenConstant = true;
        }
    }
    if (soleConstant && stage != D3D12_SHADER_VISIBILITY_ALL)
    {
        D3D12_SHADER_BUFFER_DESC cb{};
        auto* buffer = info.GetConstantBufferByName(soleConstant);
        if (buffer && SUCCEEDED(buffer->GetDesc(&cb)) && cb.Type == D3D_CT_CBUFFER)
            singleConstantBytes = cb.Size;
    }
    status = S_OK;
}

HRESULT Layout::Create(ID3D12Device* device, const D3D12_SHADER_BYTECODE* programs, UINT count, Packing packing, Layout* direct)
try
{
    if (!device || !programs || !count || count > 5 || direct == this) return E_INVALIDARG;
    ShaderBindings reflected[5];
    const ShaderBindings* inputs[5]{};
    for (UINT i = 0; i < count; ++i)
    {
        const auto& shader = programs[i];
        if (!shader.pShaderBytecode || !shader.BytecodeLength) return E_INVALIDARG;
        pipeline_time::Timer reflection{pipeline_time::stats.reflect};
        ComPtr<ID3D12ShaderReflection> info;
        HRESULT hr = D3DReflect(shader.pShaderBytecode, shader.BytecodeLength, IID_PPV_ARGS(&info));
        if (FAILED(hr)) return hr;
        D3D12_SHADER_DESC desc{};
        hr = info->GetDesc(&desc);
        if (FAILED(hr)) return hr;
        reflected[i] = ShaderBindings(*info.Get(), desc);
        if (FAILED(reflected[i].status)) return reflected[i].status;
        inputs[i] = &reflected[i];
    }
    return CreateReflected(device, inputs, count, packing, direct);
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }

HRESULT Layout::CreateReflected(ID3D12Device* device, const ShaderBindings* const* inputs, UINT count,
    Packing packing, Layout* direct, Pipelines* shared)
try
{
    if (!device || !inputs || !count || count > 5 || direct == this) return E_INVALIDARG;
    Layout next;
    UINT stages = 0;
    std::vector<std::vector<D3D12_DESCRIPTOR_RANGE>> ranges;
    for (UINT i = 0; i < count; ++i)
    {
        if (!inputs[i]) return E_INVALIDARG;
        const auto& shader = *inputs[i];
        if (FAILED(shader.status)) return shader.status;
        const auto stage = shader.stage;
        if (stages & (1u << stage)) return E_INVALIDARG;
        stages |= 1u << stage;
        next.compute = stage == D3D12_SHADER_VISIBILITY_ALL;
        if (next.compute && count != 1) return E_INVALIDARG;
        // Preserve reflection order inside each table. Only Scene opts into
        // independent CBV updates, so other users keep their root indices.
        enum : UINT { Constants, Views, Samplers, GroupCount };
        constexpr auto resources = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        StageTable stageTables[GroupCount] = {{stage, resources, {}}, {stage, resources, {}},
            {stage, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, {}}};
        std::vector<D3D12_DESCRIPTOR_RANGE> groups[GroupCount];
        for (const auto& binding : shader.bindings)
        {
            D3D12_DESCRIPTOR_RANGE_TYPE type{};
            if (!kind(binding.type, type)) return E_NOTIMPL;
            const bool samplers = type == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
            const bool constants = type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV && packing == Packing::SeparateConstants;
            const UINT group = samplers ? Samplers : constants ? Constants : Views;
            auto& slots = stageTables[group].slots;
            const UINT maximum = samplers ? D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE :
                D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_1;
            const auto used = samplers ? slots.size() : stageTables[Constants].slots.size() + stageTables[Views].slots.size();
            if (!binding.count || binding.count > maximum - used ||
                binding.index > UINT_MAX - (binding.count - 1)) return E_INVALIDARG;
            // A root descriptor carries no size or null sentinel. Keep the table
            // variant for arrays, missing buffers, short buffers and compute.
            if (direct && constants) stageTables[group].directBytes = shader.singleConstantBytes;
            groups[group].push_back({type, binding.count, binding.index, binding.space,
                static_cast<UINT>(slots.size())});
            for (UINT k = 0; k < binding.count; ++k)
                slots.push_back({type, binding.index + k, binding.space, binding.dimension,
                    binding.type, binding.returnType, binding.stride});
        }
        for (UINT group = 0; group < GroupCount; ++group)
        {
            if (groups[group].empty()) continue;
            ranges.push_back(std::move(groups[group]));
            next.tables.push_back(std::move(stageTables[group]));
        }
    }
    std::vector<D3D12_ROOT_PARAMETER> params(ranges.size());
    for (size_t i = 0; i < params.size(); ++i)
    {
        params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[i].ShaderVisibility = next.tables[i].stage;
        params[i].DescriptorTable = {static_cast<UINT>(ranges[i].size()), ranges[i].data()};
    }
    D3D12_ROOT_SIGNATURE_DESC desc{};
    desc.NumParameters = static_cast<UINT>(params.size());
    desc.pParameters = params.data();
    if (!next.compute) desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    const auto create = [&](Layout& layout) -> HRESULT {
        pipeline_time::Timer rootTime{pipeline_time::stats.roots};
        ComPtr<ID3DBlob> bytes;
        const HRESULT result = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &bytes, nullptr);
        if (FAILED(result)) return result;
        if (shared)
            return shared->Root(bytes->GetBufferPointer(), bytes->GetBufferSize(), layout.root.ReleaseAndGetAddressOf());
        return device->CreateRootSignature(0, bytes->GetBufferPointer(), bytes->GetBufferSize(),
            IID_PPV_ARGS(&layout.root));
    };
    HRESULT hr = create(next);
    if (FAILED(hr)) return hr;
    if (direct)
    {
        Layout alternate;
        for (size_t i = 0; i < params.size(); ++i)
        {
            auto& table = next.tables[i];
            if (!table.directBytes) continue;
            if (alternate.tables.empty()) alternate.tables = next.tables;
            table.directBytes = 0;
            params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            params[i].Descriptor = {table.slots.front().index, 0};
        }
        // At most three parameters per graphics stage and one extra DWORD
        // per promoted CBV, well inside the 64-DWORD root budget.
        if (!alternate.tables.empty())
        {
            hr = create(alternate);
            if (FAILED(hr)) return hr;
        }
        *direct = std::move(alternate);
    }
    *this = std::move(next);
    return S_OK;
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}
