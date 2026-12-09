#pragma once
#include "Resources.h"
#include "Programs.h"
#include "Views.h"
#include "Queries.h"
#include "Images.h"
#include <memory>

namespace dx12::scene
{
// The renderer supplies material descriptions and bindings. No runtime device is created
// here. The recorder owns the D3D12 queue, command lists and frame storage.
class Context final : public Object, public Resources, public Programs, public Views, public Queries
{
public:
    explicit Context(Recorder&);
    ~Context() override;
    HRESULT Initialize();
    HRESULT Status() const;
    const char* FailedOperation() const;
    Recorder& Recording() { return Resources::recording; }
    Images images;
    HRESULT GetDeviceRemovedReason() const;
    void RSGetViewports(UINT* count, D3D11_VIEWPORT*);
    void ClearState();
    void Flush();
    void IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY);
    bool CanUsePositionOnlyMesh() const;
    void IASetInputLayout(InputLayout*);
    void IASetIndexBuffer(Buffer*, DXGI_FORMAT, UINT offset);
    void IASetVertexBuffers(UINT first, UINT count, Buffer* const*, const UINT* strides, const UINT* offsets);
    void RSSetState(RasterizerState*);
    void RSSetViewports(UINT count, const D3D11_VIEWPORT*);
    void RSSetScissorRects(UINT count, const RECT*);
    void OMSetBlendState(BlendState*, const float* factor, UINT mask);
    void OMSetDepthStencilState(DepthStencilState*, UINT ref);
    void OMSetRenderTargets(UINT count, RenderTargetView* const*, DepthStencilView*);
    void OMGetRenderTargets(UINT count, RenderTargetView**, DepthStencilView**);
    void CSSetUnorderedAccessViews(UINT first, UINT count, UnorderedAccessView* const*, const UINT* initial);
    void ClearRenderTargetView(RenderTargetView*, const float* color);
    void ClearDepthStencilView(DepthStencilView*, UINT flags, float depth, UINT8 stencil);
    void Draw(UINT count, UINT first);
    void DrawIndexed(UINT count, UINT first, INT base, UINT instances = 1);
    void Dispatch(UINT x, UINT y, UINT z);
    void VSSetShader(VertexShader*, void*, UINT);
    void VSSetConstantBuffers(UINT, UINT, Buffer* const*);
    void VSSetShaderResources(UINT, UINT, ShaderResourceView* const*);
    void VSSetSamplers(UINT, UINT, SamplerState* const*);
    void PSSetShader(PixelShader*, void*, UINT);
    void PSSetConstantBuffers(UINT, UINT, Buffer* const*);
    void PSSetShaderResources(UINT, UINT, ShaderResourceView* const*);
    void PSSetSamplers(UINT, UINT, SamplerState* const*);
    void GSSetShader(GeometryShader*, void*, UINT);
    void GSSetConstantBuffers(UINT, UINT, Buffer* const*);
    void GSSetShaderResources(UINT, UINT, ShaderResourceView* const*);
    void GSSetSamplers(UINT, UINT, SamplerState* const*);
    void HSSetShader(HullShader*, void*, UINT);
    void HSSetConstantBuffers(UINT, UINT, Buffer* const*);
    void HSSetShaderResources(UINT, UINT, ShaderResourceView* const*);
    void HSSetSamplers(UINT, UINT, SamplerState* const*);
    void DSSetShader(DomainShader*, void*, UINT);
    void DSSetConstantBuffers(UINT, UINT, Buffer* const*);
    void DSSetShaderResources(UINT, UINT, ShaderResourceView* const*);
    void DSSetSamplers(UINT, UINT, SamplerState* const*);
    void CSSetShader(ComputeShader*, void*, UINT);
    void CSSetConstantBuffers(UINT, UINT, Buffer* const*);
    void CSSetShaderResources(UINT, UINT, ShaderResourceView* const*);
    void CSSetSamplers(UINT, UINT, SamplerState* const*);

private:
    struct State;
    std::unique_ptr<State> state;
};
}
