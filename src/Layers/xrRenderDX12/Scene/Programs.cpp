#include "Programs.h"
#include "../ShaderLoadTimings.h"
#include <d3d12shader.h>
#include <d3dcompiler.h>
#include <cstring>
#include <new>
#include <type_traits>

namespace dx12::scene
{
using Microsoft::WRL::ComPtr;
namespace
{
std::atomic<UINT64> nextId{1};

// The reduced shadow mesh supplies float3 POSITION0 (the input assembler fills w).
// PSO validation requires even declared inputs whose ReadWriteMask is zero.
bool acceptsPositionOnlyMesh(ID3D12ShaderReflection& reflection, UINT count)
{
    bool position = false;
    for (UINT i = 0; i < count; ++i)
    {
        D3D12_SIGNATURE_PARAMETER_DESC input{};
        if (FAILED(reflection.GetInputParameterDesc(i, &input))) return false;
        // The reduced mesh changes vertex numbering, so SV_VertexID also needs the full mesh.
        if (input.SystemValueType == D3D_NAME_INSTANCE_ID)
            continue;
        if (input.SystemValueType != D3D_NAME_UNDEFINED || !input.SemanticName ||
            _stricmp(input.SemanticName, "POSITION") != 0 || input.SemanticIndex != 0 ||
            input.ComponentType != D3D_REGISTER_COMPONENT_FLOAT32)
            return false;
        position = true;
    }
    return position;
}

// The shared enumerators have the same SDK values. Check their domains before
// conversion. Disabled fields may be zero in the source but need legal PSO defaults.
bool factor(D3D11_BLEND value)
{
    return (value >= D3D11_BLEND_ZERO && value <= D3D11_BLEND_SRC_ALPHA_SAT) ||
        (value >= D3D11_BLEND_BLEND_FACTOR && value <= D3D11_BLEND_INV_SRC1_ALPHA);
}

bool operation(D3D11_BLEND_OP value)
{
    return value >= D3D11_BLEND_OP_ADD && value <= D3D11_BLEND_OP_MAX;
}

bool comparison(D3D11_COMPARISON_FUNC value)
{
    return value >= D3D11_COMPARISON_NEVER && value <= D3D11_COMPARISON_ALWAYS;
}

bool stencil(D3D11_STENCIL_OP value)
{
    return value >= D3D11_STENCIL_OP_KEEP && value <= D3D11_STENCIL_OP_DECR;
}

bool face(const D3D11_DEPTH_STENCILOP_DESC& src, bool enabled, D3D12_DEPTH_STENCILOP_DESC& dst)
{
    if (!stencil(src.StencilFailOp) || !stencil(src.StencilDepthFailOp) ||
        !stencil(src.StencilPassOp) || !comparison(src.StencilFunc))
    {
        dst = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
        return !enabled;
    }
    dst = {static_cast<D3D12_STENCIL_OP>(src.StencilFailOp), static_cast<D3D12_STENCIL_OP>(src.StencilDepthFailOp),
        static_cast<D3D12_STENCIL_OP>(src.StencilPassOp), static_cast<D3D12_COMPARISON_FUNC>(src.StencilFunc)};
    return true;
}
}

ProgramObject::ProgramObject() : id(nextId.fetch_add(1, std::memory_order_relaxed)) {}

template<class T>
HRESULT Programs::CreateShader(const void* data, SIZE_T size, void* linkage, UINT stage, T** out)
try
{
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!data || !size || size > UINT_MAX || linkage) return E_INVALIDARG;
    RL_SHADER_TIME(validation, validate);
    ComPtr<ID3D12ShaderReflection> reflection;
    HRESULT hr = D3DReflect(data, size, IID_PPV_ARGS(&reflection));
    if (FAILED(hr)) return hr;
    D3D12_SHADER_DESC desc{};
    hr = reflection->GetDesc(&desc);
    if (FAILED(hr)) return hr;
    // D3DReflect also succeeds on stripped DXBC. The creator string belongs to
    // RDEF, the same metadata Layout needs to enumerate resource bindings.
    if (!desc.Creator || !*desc.Creator) return E_INVALIDARG;
    const UINT major = D3D12_SHVER_GET_MAJOR(desc.Version);
    const UINT minor = D3D12_SHVER_GET_MINOR(desc.Version);
    if (D3D12_SHVER_GET_TYPE(desc.Version) != stage || (major != 4 && major != 5) || minor > 1)
        return E_INVALIDARG;
    native::ShaderBindings bindings(*reflection.Get(), desc);
    RL_SHADER_STOP(validation);
    if constexpr (std::is_same_v<T, VertexShader>)
        *out = new T(static_cast<const BYTE*>(data), size, std::move(bindings),
            acceptsPositionOnlyMesh(*reflection.Get(), desc.InputParameters));
    else
        *out = new T(static_cast<const BYTE*>(data), size, std::move(bindings));
    return S_OK;
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }

HRESULT Programs::CreateVertexShader(const void* data, SIZE_T size, void* linkage, VertexShader** out)
{
    return CreateShader(data, size, linkage, D3D12_SHVER_VERTEX_SHADER, out);
}

HRESULT Programs::CreatePixelShader(const void* data, SIZE_T size, void* linkage, PixelShader** out)
{
    return CreateShader(data, size, linkage, D3D12_SHVER_PIXEL_SHADER, out);
}

HRESULT Programs::CreateGeometryShader(const void* data, SIZE_T size, void* linkage, GeometryShader** out)
{
    return CreateShader(data, size, linkage, D3D12_SHVER_GEOMETRY_SHADER, out);
}

HRESULT Programs::CreateHullShader(const void* data, SIZE_T size, void* linkage, HullShader** out)
{
    return CreateShader(data, size, linkage, D3D12_SHVER_HULL_SHADER, out);
}

HRESULT Programs::CreateDomainShader(const void* data, SIZE_T size, void* linkage, DomainShader** out)
{
    return CreateShader(data, size, linkage, D3D12_SHVER_DOMAIN_SHADER, out);
}

HRESULT Programs::CreateComputeShader(const void* data, SIZE_T size, void* linkage, ComputeShader** out)
{
    return CreateShader(data, size, linkage, D3D12_SHVER_COMPUTE_SHADER, out);
}

InputLayout::InputLayout(const D3D11_INPUT_ELEMENT_DESC* src, UINT count) : names(count), elements(count)
{
    for (UINT i = 0; i < count; ++i)
    {
        const auto& e = src[i];
        names[i] = e.SemanticName;
        elements[i] = {names[i].c_str(), e.SemanticIndex, e.Format, e.InputSlot, e.AlignedByteOffset,
            e.InputSlotClass == D3D11_INPUT_PER_VERTEX_DATA ? D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA :
                D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, e.InstanceDataStepRate};
    }
}

HRESULT Programs::CreateInputLayout(const D3D11_INPUT_ELEMENT_DESC* src, UINT count,
    const void* signature, SIZE_T size, InputLayout** out)
try
{
    if (!out) return E_POINTER;
    *out = nullptr;
    if ((count && !src) || count > D3D12_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT ||
        !signature || !size || size > UINT_MAX) return E_INVALIDARG;
    // The caller passes an extracted signature, which has no executable stage to reflect.
    // The graphics PSO validates its actual vertex shader against these elements.
    ComPtr<ID3DBlob> input;
    const HRESULT hr = D3DGetInputSignatureBlob(signature, size, &input);
    if (FAILED(hr)) return hr;
    for (UINT i = 0; i < count; ++i)
    {
        const auto& e = src[i];
        if (!e.SemanticName || !*e.SemanticName || e.Format == DXGI_FORMAT_UNKNOWN ||
            e.InputSlot >= D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT ||
            (e.InputSlotClass != D3D11_INPUT_PER_VERTEX_DATA && e.InputSlotClass != D3D11_INPUT_PER_INSTANCE_DATA) ||
            (e.InputSlotClass == D3D11_INPUT_PER_VERTEX_DATA && e.InstanceDataStepRate)) return E_INVALIDARG;
    }
    *out = new InputLayout(src, count);
    return S_OK;
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }

HRESULT Programs::CreateBlendState(const D3D11_BLEND_DESC* src, BlendState** out)
{
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!src) return E_INVALIDARG;
    D3D12_BLEND_DESC dst{};
    dst.AlphaToCoverageEnable = src->AlphaToCoverageEnable;
    dst.IndependentBlendEnable = src->IndependentBlendEnable;
    for (UINT i = 0; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
    {
        const auto& s = src->RenderTarget[i];
        auto& t = dst.RenderTarget[i];
        t.LogicOp = D3D12_LOGIC_OP_NOOP;
        t.RenderTargetWriteMask = s.RenderTargetWriteMask;
        if (!factor(s.SrcBlend) || !factor(s.DestBlend) || !operation(s.BlendOp) ||
            !factor(s.SrcBlendAlpha) || !factor(s.DestBlendAlpha) || !operation(s.BlendOpAlpha))
        {
            if (s.BlendEnable && (!i || src->IndependentBlendEnable)) return E_INVALIDARG;
            t.SrcBlend = t.SrcBlendAlpha = D3D12_BLEND_ONE;
            t.DestBlend = t.DestBlendAlpha = D3D12_BLEND_ZERO;
            t.BlendOp = t.BlendOpAlpha = D3D12_BLEND_OP_ADD;
            continue;
        }
        t.BlendEnable = s.BlendEnable;
        t.SrcBlend = static_cast<D3D12_BLEND>(s.SrcBlend);
        t.DestBlend = static_cast<D3D12_BLEND>(s.DestBlend);
        t.BlendOp = static_cast<D3D12_BLEND_OP>(s.BlendOp);
        t.SrcBlendAlpha = static_cast<D3D12_BLEND>(s.SrcBlendAlpha);
        t.DestBlendAlpha = static_cast<D3D12_BLEND>(s.DestBlendAlpha);
        t.BlendOpAlpha = static_cast<D3D12_BLEND_OP>(s.BlendOpAlpha);
    }
    *out = new (std::nothrow) BlendState(*src, dst);
    return *out ? S_OK : E_OUTOFMEMORY;
}

HRESULT Programs::CreateRasterizerState(const D3D11_RASTERIZER_DESC* src, RasterizerState** out)
{
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!src || (src->FillMode != D3D11_FILL_SOLID && src->FillMode != D3D11_FILL_WIREFRAME) ||
        src->CullMode < D3D11_CULL_NONE || src->CullMode > D3D11_CULL_BACK) return E_INVALIDARG;
    // ScissorEnable remains in GetDesc for the dynamic rectangle at draw time.
    const D3D12_RASTERIZER_DESC dst{static_cast<D3D12_FILL_MODE>(src->FillMode),
        static_cast<D3D12_CULL_MODE>(src->CullMode), src->FrontCounterClockwise, src->DepthBias,
        src->DepthBiasClamp, src->SlopeScaledDepthBias, src->DepthClipEnable, src->MultisampleEnable,
        src->AntialiasedLineEnable, 0, D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF};
    *out = new (std::nothrow) RasterizerState(*src, dst);
    return *out ? S_OK : E_OUTOFMEMORY;
}

HRESULT Programs::CreateDepthStencilState(const D3D11_DEPTH_STENCIL_DESC* src, DepthStencilState** out)
{
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!src || (src->DepthWriteMask != D3D11_DEPTH_WRITE_MASK_ZERO && src->DepthWriteMask != D3D11_DEPTH_WRITE_MASK_ALL) ||
        (src->DepthEnable && !comparison(src->DepthFunc))) return E_INVALIDARG;
    D3D12_DEPTH_STENCIL_DESC dst{};
    dst.DepthEnable = src->DepthEnable;
    dst.DepthWriteMask = static_cast<D3D12_DEPTH_WRITE_MASK>(src->DepthWriteMask);
    dst.DepthFunc = comparison(src->DepthFunc) ? static_cast<D3D12_COMPARISON_FUNC>(src->DepthFunc) :
        D3D12_COMPARISON_FUNC_LESS;
    dst.StencilEnable = src->StencilEnable;
    dst.StencilReadMask = src->StencilReadMask;
    dst.StencilWriteMask = src->StencilWriteMask;
    if (!face(src->FrontFace, src->StencilEnable != FALSE, dst.FrontFace) ||
        !face(src->BackFace, src->StencilEnable != FALSE, dst.BackFace)) return E_INVALIDARG;
    *out = new (std::nothrow) DepthStencilState(*src, dst);
    return *out ? S_OK : E_OUTOFMEMORY;
}
}
