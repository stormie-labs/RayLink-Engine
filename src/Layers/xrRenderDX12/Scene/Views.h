#pragma once
#include "Resources.h"
#include "Recorder.h"

namespace dx12::scene
{
namespace detail
{
struct DescriptorPool;
struct Range
{
    UINT mip{}, levels{1}, slice{}, slices{1}, plane{}, planes{1}, readOnly{};
    bool whole{};
};
}

// Each returned CPU handle remains immutable through submission, including after
// a dynamic buffer rename or release of its last scene reference.
class Descriptor : public Object
{
public:
    HRESULT Handle(Recorder&, D3D12_CPU_DESCRIPTOR_HANDLE*);
    // Identity only. Handle pins the lease through the recording fence.
    const IUnknown* LeaseFor(ID3D12Resource* current) const
    {
        return backing == current ? lease.Get() : nullptr;
    }

protected:
    explicit Descriptor(D3D12_DESCRIPTOR_HEAP_TYPE kind) : type(kind) {}
    bool Owns(ID3D12Device*) const;
    virtual void Write(ID3D12Device*, D3D12_CPU_DESCRIPTOR_HANDLE) const = 0;
    Microsoft::WRL::ComPtr<Resource> resource;

private:
    friend class Views;
    bool dynamicBuffer{};
    HRESULT Refresh(ID3D12Device*);
    D3D12_DESCRIPTOR_HEAP_TYPE type;
    std::shared_ptr<detail::DescriptorPool> pool;
    Microsoft::WRL::ComPtr<IUnknown> lease;
    D3D12_CPU_DESCRIPTOR_HANDLE handle{};
    ID3D12Resource* backing{}; // Owned by lease.
};

class DepthStencilView;

class View : public Descriptor
{
public:
    Resource* Target() const { return resource.Get(); }
    void GetResource(Resource** out) const
    {
        if (out) resource.CopyTo(out);
    }
    bool ConflictsWithRead(const View& reader) const;
    HRESULT Transition(Recorder&, D3D12_RESOURCE_STATES, const DepthStencilView* simultaneousDepth = nullptr);

protected:
    using Descriptor::Descriptor;

private:
    friend class Views;
    UINT SharedPlanes(const View&) const;
    detail::Range range;
};

class ShaderResourceView final : public View
{
public:
    void GetDesc(D3D11_SHADER_RESOURCE_VIEW_DESC* out) const
    {
        if (out) *out = desc;
    }

private:
    friend class Views;
    ShaderResourceView() : View(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {}
    void Write(ID3D12Device*, D3D12_CPU_DESCRIPTOR_HANDLE) const override;
    D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
    D3D12_SHADER_RESOURCE_VIEW_DESC converted{};
};

class RenderTargetView final : public View
{
public:
    void GetDesc(D3D11_RENDER_TARGET_VIEW_DESC* out) const
    {
        if (out) *out = desc;
    }

private:
    friend class Views;
    RenderTargetView() : View(D3D12_DESCRIPTOR_HEAP_TYPE_RTV) {}
    void Write(ID3D12Device*, D3D12_CPU_DESCRIPTOR_HANDLE) const override;
    D3D11_RENDER_TARGET_VIEW_DESC desc{};
    D3D12_RENDER_TARGET_VIEW_DESC converted{};
};

class DepthStencilView final : public View
{
public:
    void GetDesc(D3D11_DEPTH_STENCIL_VIEW_DESC* out) const
    {
        if (out) *out = desc;
    }

private:
    friend class Views;
    DepthStencilView() : View(D3D12_DESCRIPTOR_HEAP_TYPE_DSV) {}
    void Write(ID3D12Device*, D3D12_CPU_DESCRIPTOR_HANDLE) const override;
    D3D11_DEPTH_STENCIL_VIEW_DESC desc{};
    D3D12_DEPTH_STENCIL_VIEW_DESC converted{};
};

class UnorderedAccessView final : public View
{
public:
    void GetDesc(D3D11_UNORDERED_ACCESS_VIEW_DESC* out) const
    {
        if (out) *out = desc;
    }

private:
    friend class Views;
    UnorderedAccessView() : View(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {}
    void Write(ID3D12Device*, D3D12_CPU_DESCRIPTOR_HANDLE) const override;
    D3D11_UNORDERED_ACCESS_VIEW_DESC desc{};
    D3D12_UNORDERED_ACCESS_VIEW_DESC converted{};
};

class SamplerState final : public Descriptor
{
public:
    void GetDesc(D3D11_SAMPLER_DESC* out) const
    {
        if (out) *out = desc;
    }

private:
    friend class Views;
    SamplerState() : Descriptor(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {}
    void Write(ID3D12Device*, D3D12_CPU_DESCRIPTOR_HANDLE) const override;
    D3D11_SAMPLER_DESC desc{};
};

class Views
{
public:
    explicit Views(Recorder&);
    HRESULT CreateShaderResourceView(Resource*, const D3D11_SHADER_RESOURCE_VIEW_DESC*, ShaderResourceView**);
    HRESULT CreateRenderTargetView(Resource*, const D3D11_RENDER_TARGET_VIEW_DESC*, RenderTargetView**);
    HRESULT CreateDepthStencilView(Resource*, const D3D11_DEPTH_STENCIL_VIEW_DESC*, DepthStencilView**);
    HRESULT CreateUnorderedAccessView(Resource*, const D3D11_UNORDERED_ACCESS_VIEW_DESC*, UnorderedAccessView**);
    HRESULT CreateSamplerState(const D3D11_SAMPLER_DESC*, SamplerState**);

private:
    template<class T, class D> HRESULT Create(Resource*, const D*, T**);
    Recorder& recorder;
    std::shared_ptr<detail::DescriptorPool> pool;
};
}
