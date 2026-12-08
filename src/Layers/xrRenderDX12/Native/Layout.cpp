#include "Layout.h"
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

HRESULT Layout::Create(ID3D12Device* device, const D3D12_SHADER_BYTECODE* programs, UINT count, Packing packing)
try
{
    if (!device || !programs || !count || count > 5) return E_INVALIDARG;
    Layout next;
    UINT stages = 0;
    std::vector<std::vector<D3D12_DESCRIPTOR_RANGE>> ranges;
    for (UINT i = 0; i < count; ++i)
    {
        const auto& shader = programs[i];
        if (!shader.pShaderBytecode || !shader.BytecodeLength) return E_INVALIDARG;
        ComPtr<ID3D12ShaderReflection> info;
        HRESULT hr = D3DReflect(shader.pShaderBytecode, shader.BytecodeLength, IID_PPV_ARGS(&info));
        if (FAILED(hr)) return hr;
        D3D12_SHADER_DESC desc{};
        hr = info->GetDesc(&desc);
        if (FAILED(hr)) return hr;
        D3D12_SHADER_VISIBILITY stage{};
        if (!visibility(desc.Version, stage) || (stages & (1u << stage))) return E_INVALIDARG;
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
        for (UINT j = 0; j < desc.BoundResources; ++j)
        {
            D3D12_SHADER_INPUT_BIND_DESC binding{};
            hr = info->GetResourceBindingDesc(j, &binding);
            if (FAILED(hr)) return hr;
            D3D12_DESCRIPTOR_RANGE_TYPE type{};
            if (!kind(binding.Type, type)) return E_NOTIMPL;
            const bool samplers = type == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
            const bool constants = type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV && packing == Packing::SeparateConstants;
            const UINT group = samplers ? Samplers : constants ? Constants : Views;
            auto& slots = stageTables[group].slots;
            const UINT maximum = samplers ? D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE :
                D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_1;
            const auto used = samplers ? slots.size() : stageTables[Constants].slots.size() + stageTables[Views].slots.size();
            if (!binding.BindCount || binding.BindCount > maximum - used ||
                binding.BindPoint > UINT_MAX - (binding.BindCount - 1)) return E_INVALIDARG;
            groups[group].push_back({type, binding.BindCount, binding.BindPoint, binding.Space,
                static_cast<UINT>(slots.size())});
            for (UINT k = 0; k < binding.BindCount; ++k)
                slots.push_back({type, binding.BindPoint + k, binding.Space, binding.Dimension,
                    binding.Type, binding.ReturnType, binding.Type == D3D_SIT_STRUCTURED ? binding.NumSamples : 0});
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
    ComPtr<ID3DBlob> bytes;
    HRESULT hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &bytes, nullptr);
    if (FAILED(hr)) return hr;
    hr = device->CreateRootSignature(0, bytes->GetBufferPointer(), bytes->GetBufferSize(),
        IID_PPV_ARGS(&next.root));
    if (FAILED(hr)) return hr;
    *this = std::move(next);
    return S_OK;
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}
