#pragma once
#include <d3d12.h>
#include <d3d12shader.h>
#include <wrl/client.h>
#include <vector>

namespace dx12::native
{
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
};

class Layout
{
public:
    enum class Packing { ByHeap, SeparateConstants };
    // Reflect once at material creation, before stripping shader metadata.
    HRESULT Create(ID3D12Device*, const D3D12_SHADER_BYTECODE*, UINT count, Packing = Packing::ByHeap);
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
