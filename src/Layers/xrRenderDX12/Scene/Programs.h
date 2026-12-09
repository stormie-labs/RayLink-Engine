#pragma once
#include "Object.h"
#include "../Native/Layout.h"
#include <utility>
#include <d3d11.h>
#include <string>
#include <vector>

namespace dx12::scene
{
class Recorder;

// Keys outlive CPU objects in the pipeline cache. An address can be reused.
class ProgramObject : public Object
{
public:
    UINT64 Id() const { return id; }

protected:
    ProgramObject();

private:
    const UINT64 id;
};

class Shader : public ProgramObject
{
public:
    const native::ShaderBindings& Bindings() const { return bindings_; }
    D3D12_SHADER_BYTECODE Bytes() const { return {code.data(), code.size()}; }

protected:
    Shader(const BYTE* data, SIZE_T size, native::ShaderBindings bindings)
        : code(data, data + size), bindings_(std::move(bindings)) {}

private:
    const std::vector<BYTE> code;
    const native::ShaderBindings bindings_;
};

class VertexShader final : public Shader
{
public:
    bool AcceptsPositionOnlyMesh() const { return acceptsPositionOnlyMesh; }

private:
    friend class Programs;
    VertexShader(const BYTE* data, SIZE_T size, native::ShaderBindings bindings, bool positionOnly)
        : Shader(data, size, std::move(bindings)), acceptsPositionOnlyMesh(positionOnly) {}
    const bool acceptsPositionOnlyMesh;
};
class PixelShader final : public Shader { friend class Programs; using Shader::Shader; };
class GeometryShader final : public Shader { friend class Programs; using Shader::Shader; };
class HullShader final : public Shader { friend class Programs; using Shader::Shader; };
class DomainShader final : public Shader { friend class Programs; using Shader::Shader; };
class ComputeShader final : public Shader { friend class Programs; using Shader::Shader; };

class InputLayout final : public ProgramObject
{
public:
    D3D12_INPUT_LAYOUT_DESC Layout() const { return {elements.data(), static_cast<UINT>(elements.size())}; }

private:
    friend class Programs;
    InputLayout(const D3D11_INPUT_ELEMENT_DESC*, UINT);
    std::vector<std::string> names;
    std::vector<D3D12_INPUT_ELEMENT_DESC> elements;
};

template<class Original, class Converted>
class PipelineState : public ProgramObject
{
public:
    void GetDesc(Original* out) const { *out = source; }
    const Converted& Native() const { return converted; }

protected:
    PipelineState(const Original& desc, const Converted& value) : source(desc), converted(value) {}

private:
    const Original source;
    const Converted converted;
};

class BlendState final : public PipelineState<D3D11_BLEND_DESC, D3D12_BLEND_DESC>
{
    friend class Programs;
    using PipelineState::PipelineState;
};
class RasterizerState final : public PipelineState<D3D11_RASTERIZER_DESC, D3D12_RASTERIZER_DESC>
{
    friend class Programs;
    using PipelineState::PipelineState;
};
class DepthStencilState final : public PipelineState<D3D11_DEPTH_STENCIL_DESC, D3D12_DEPTH_STENCIL_DESC>
{
    friend class Programs;
    using PipelineState::PipelineState;
};

class Programs
{
public:
    // Loader threads only build immutable CPU descriptions. The recording thread
    // creates the PSO once the complete stage set and attachment formats are known.
    explicit Programs(Recorder&) {}
    HRESULT CreateVertexShader(const void*, SIZE_T, void*, VertexShader**);
    HRESULT CreatePixelShader(const void*, SIZE_T, void*, PixelShader**);
    HRESULT CreateGeometryShader(const void*, SIZE_T, void*, GeometryShader**);
    HRESULT CreateHullShader(const void*, SIZE_T, void*, HullShader**);
    HRESULT CreateDomainShader(const void*, SIZE_T, void*, DomainShader**);
    HRESULT CreateComputeShader(const void*, SIZE_T, void*, ComputeShader**);
    HRESULT CreateInputLayout(const D3D11_INPUT_ELEMENT_DESC*, UINT, const void*, SIZE_T, InputLayout**);
    HRESULT CreateBlendState(const D3D11_BLEND_DESC*, BlendState**);
    HRESULT CreateRasterizerState(const D3D11_RASTERIZER_DESC*, RasterizerState**);
    HRESULT CreateDepthStencilState(const D3D11_DEPTH_STENCIL_DESC*, DepthStencilState**);

private:
    template<class T> HRESULT CreateShader(const void*, SIZE_T, void*, UINT stage, T**);
};
}
