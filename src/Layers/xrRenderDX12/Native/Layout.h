#pragma once
#include <d3d12.h>
#include <d3d12shader.h>
#include <wrl/client.h>
#include <vector>

namespace dx12::native
{
class Pipelines;

// Register numbers belong to the shader stage. Tables pack only referenced
// descriptors, so t7 and t31 do not reserve 32 heap entries for every draw.
struct Register
{
    D3D12_DESCRIPTOR_RANGE_TYPE type;
    UINT index, space;
    D3D_SRV_DIMENSION dimension;
    D3D_SHADER_INPUT_TYPE input;
    D3D_RESOURCE_RETURN_TYPE returnType;
    UINT structureStride;
};
struct StageTable
{
    D3D12_SHADER_VISIBILITY stage;
    D3D12_DESCRIPTOR_HEAP_TYPE heap;
    std::vector<Register> slots;
    // Nonzero only in the optional graphics layout. This parameter is a root CBV.
    UINT directBytes{};
};

// Own only the values needed after reflection. Names in the SDK descriptors
// point into the reflection object and expire before the first material draw.
class ShaderBindings
{
public:
    ShaderBindings() = default;
    ShaderBindings(ID3D12ShaderReflection&, const D3D12_SHADER_DESC&);

private:
    friend class Layout;
    struct Binding
    {
        D3D_SHADER_INPUT_TYPE type;
        UINT count, index, space;
        D3D_SRV_DIMENSION dimension;
        D3D_RESOURCE_RETURN_TYPE returnType;
        UINT stride;
    };
    HRESULT status = E_INVALIDARG;
    D3D12_SHADER_VISIBILITY stage{};
    UINT singleConstantBytes{};
    std::vector<Binding> bindings;
};

class Layout
{
public:
    enum class Packing { ByHeap, SeparateConstants };
    // Raw bytecode callers and validated scene shaders share the same packing.
    HRESULT Create(ID3D12Device*, const D3D12_SHADER_BYTECODE*, UINT count, Packing = Packing::ByHeap,
        Layout* direct = nullptr);
    // shared: root signatures come from its interning, so equal layouts share one with stored pipelines.
    HRESULT CreateReflected(ID3D12Device*, const ShaderBindings* const*, UINT count, Packing,
        Layout* direct = nullptr, Pipelines* shared = nullptr);
    ID3D12RootSignature* Root() const { return root.Get(); }
    bool IsCompute() const { return compute; }
    // Position in this array is the root parameter index.
    const std::vector<StageTable>& Tables() const { return tables; }

private:
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    std::vector<StageTable> tables;
    bool compute{};
};
}
