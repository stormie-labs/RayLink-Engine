#pragma once
#include <d3d12.h>
#include <DirectXMath.h>
#include <wrl/client.h>

namespace RayLinkFsr
{
struct MotionCamera
{
    DirectX::XMFLOAT4X4 currentToPrevious;
    float width, height, jitterX, jitterY;
    unsigned hasSkin;
};

// All four surfaces enter and leave in NON_PIXEL_SHADER_RESOURCE. The scene
// owns them until the last submission completes. Bindings are immutable per resize.
class Motion
{
public:
    HRESULT Initialize(ID3D12Device*, ID3D12Resource* depth, ID3D12Resource* skin,
        ID3D12Resource* z, ID3D12Resource* velocity, void (*log)(const char*));
    void Record(ID3D12GraphicsCommandList*, MotionCamera camera) const;

private:
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> views;
    ID3D12Resource* outputs[2]{};
    UINT width{}, height{};
};
}
