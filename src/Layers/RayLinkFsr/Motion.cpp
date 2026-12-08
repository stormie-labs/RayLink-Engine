#include "Motion.h"
#include <d3dcompiler.h>
#include <utility>

namespace RayLinkFsr
{
using Microsoft::WRL::ComPtr;
namespace
{
constexpr UINT words = sizeof(MotionCamera) / sizeof(UINT);
static_assert(words == 21 && sizeof(MotionCamera) == words * sizeof(UINT));
constexpr UINT groupSize = 8; // Temporal.hlsl.inl, motion
bool matches(ID3D12Resource* image, UINT width, UINT height, DXGI_FORMAT format, bool writable)
{
    if (!image) return false;
    const auto d = image->GetDesc();
    return d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.Width == width && d.Height == height &&
        d.DepthOrArraySize == 1 && d.MipLevels == 1 && d.SampleDesc.Count == 1 && d.Format == format &&
        (writable ? (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0 :
            !(d.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE));
}
}

HRESULT Motion::Initialize(ID3D12Device* device, ID3D12Resource* depth, ID3D12Resource* skin,
    ID3D12Resource* z, ID3D12Resource* velocity, void (*log)(const char*))
{
    if (!device || !depth) return E_INVALIDARG;
    Motion next;
    next.width = static_cast<UINT>(depth->GetDesc().Width);
    next.height = depth->GetDesc().Height;
    if (!matches(depth, next.width, next.height, DXGI_FORMAT_R24G8_TYPELESS, false) ||
        (skin && !matches(skin, next.width, next.height, DXGI_FORMAT_R16G16_FLOAT, false)) ||
        !matches(z, next.width, next.height, DXGI_FORMAT_R32_FLOAT, true) ||
        !matches(velocity, next.width, next.height, DXGI_FORMAT_R16G16_FLOAT, true) ||
        skin == velocity) return E_INVALIDARG;

    // t1 belongs to the spatial pixel shader. Motion reads t0 and t2 only.
    D3D12_DESCRIPTOR_RANGE ranges[] = {
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 2, 0, 1},
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 2}
    };
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = {0, 0, words};
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable = {ARRAYSIZE(ranges), ranges};
    D3D12_ROOT_SIGNATURE_DESC signature{};
    signature.NumParameters = ARRAYSIZE(params);
    signature.pParameters = params;
    ComPtr<ID3DBlob> bytes, errors;
    HRESULT hr = D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, &bytes, &errors);
    if (FAILED(hr))
    {
        if (log && errors) log(static_cast<const char*>(errors->GetBufferPointer()));
        return hr;
    }
    hr = device->CreateRootSignature(0, bytes->GetBufferPointer(), bytes->GetBufferSize(),
        IID_PPV_ARGS(&next.root));
    if (FAILED(hr)) return hr;
    static constexpr char shader[] =
#include "Temporal.hlsl.inl"
    ;
    hr = D3DCompile(shader, sizeof(shader)-1, "Temporal motion", nullptr, nullptr, "motion", "cs_5_0",
        D3DCOMPILE_ENABLE_STRICTNESS, 0, bytes.ReleaseAndGetAddressOf(), errors.ReleaseAndGetAddressOf());
    if (FAILED(hr))
    {
        if (log && errors) log(static_cast<const char*>(errors->GetBufferPointer()));
        return hr;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = next.root.Get();
    desc.CS = {bytes->GetBufferPointer(), bytes->GetBufferSize()};
    hr = device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&next.pipeline));
    if (FAILED(hr)) return hr;

    D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    hr = device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&next.views));
    if (FAILED(hr)) return hr;
    auto handle = next.views->GetCPUDescriptorHandleForHeapStart();
    const UINT stride = device->GetDescriptorHandleIncrementSize(heap.Type);
    D3D12_SHADER_RESOURCE_VIEW_DESC view{};
    view.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    view.Texture2D.MipLevels = 1;
    device->CreateShaderResourceView(depth, &view, handle);
    handle.ptr += stride;
    view.Format = DXGI_FORMAT_R16G16_FLOAT;
    device->CreateShaderResourceView(skin, &view, handle);
    next.outputs[0] = z;
    next.outputs[1] = velocity;
    for (auto* output : next.outputs)
    {
        handle.ptr += stride;
        device->CreateUnorderedAccessView(output, nullptr, nullptr, handle);
    }
    *this = std::move(next);
    return S_OK;
}

void Motion::Record(ID3D12GraphicsCommandList* list, MotionCamera camera) const
{
    camera.width = static_cast<float>(width);
    camera.height = static_cast<float>(height);
    D3D12_RESOURCE_BARRIER barriers[2]{};
    for (UINT i = 0; i < ARRAYSIZE(barriers); ++i)
    {
        barriers[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barriers[i].Transition = {outputs[i], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    }
    list->ResourceBarrier(ARRAYSIZE(barriers), barriers);
    list->SetDescriptorHeaps(1, views.GetAddressOf());
    list->SetComputeRootSignature(root.Get());
    list->SetComputeRoot32BitConstants(0, words, &camera, 0);
    list->SetComputeRootDescriptorTable(1, views->GetGPUDescriptorHandleForHeapStart());
    list->SetPipelineState(pipeline.Get());
    list->Dispatch((width + groupSize - 1) / groupSize, (height + groupSize - 1) / groupSize, 1);
    for (auto& b : barriers) std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    list->ResourceBarrier(ARRAYSIZE(barriers), barriers);
}
}
