#pragma once
#include "Object.h"
#include "Recorder.h"
#include "../Native/Dds.h"
#include <d3d11.h>
#include <mutex>
#include <vector>

namespace dx12::scene
{
// The renderer uses the legacy descriptors as metadata. Only the recorder owner issues transfers.
class Resource : public Object
{
public:
    void GetType(D3D11_RESOURCE_DIMENSION* out) const { if (out) *out = dimension; }
    virtual bool ShaderReadable() const = 0;
    virtual ID3D12Resource* Native() const = 0;
    HRESULT SetPrivateData(REFGUID key, UINT size, const void* data) override
    {
        auto* resource = Native();
        return resource ? resource->SetPrivateData(key, size, data) : DXGI_ERROR_UNSUPPORTED;
    }

protected:
    explicit Resource(D3D11_RESOURCE_DIMENSION type) : dimension(type) {}
    const D3D11_RESOURCE_DIMENSION dimension;

private:
    friend class Resources;
    struct Mapping
    {
        Microsoft::WRL::ComPtr<ID3D12Resource> storage;
        std::vector<BYTE> pixels;
        D3D11_MAPPED_SUBRESOURCE data{};
        UINT index{};
        D3D11_MAP mode{};
        UINT64 pending{};
    } map;
};

namespace detail
{
// A clear hint for a typeless depth resource uses the same typed format as its view.
inline DXGI_FORMAT DefaultFormat(DXGI_FORMAT f, bool depth)
{
    switch (f)
    {
    case DXGI_FORMAT_R24G8_TYPELESS:
        return depth ? DXGI_FORMAT_D24_UNORM_S8_UINT : DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
        return depth ? DXGI_FORMAT_D32_FLOAT_S8X24_UINT : DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R32_TYPELESS:
        return depth ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS:
        return depth ? DXGI_FORMAT_D16_UNORM : DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    default:
        return f;
    }
}

// Default buffers start each execution in COMMON. Promoted reads can accumulate
// without barriers. A subsequent write must transition from their union.
// After an explicit transition to a read state, further promotion is unavailable.
struct BufferAccess
{
    D3D12_RESOURCE_STATES current = D3D12_RESOURCE_STATE_COMMON;
    bool promotable = true;

    void Begin(bool upload)
    {
        // Upload heaps stay in GENERIC_READ for the allocation's lifetime.
        current = upload ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COMMON;
        promotable = !upload;
    }

    bool Change(D3D12_RESOURCE_STATES target)
    {
        if (current == target) return false;
        if (target != D3D12_RESOURCE_STATE_COMMON && !(target & ~D3D12_RESOURCE_STATE_GENERIC_READ))
        {
            if ((current & target) == target) return false;
            if (promotable)
            {
                current |= target;
                return false;
            }
        }
        current = target;
        promotable = target == D3D12_RESOURCE_STATE_COMMON;
        return true;
    }
};
}

class Buffer final : public Resource
{
public:
    ID3D12Resource* Native() const override { return active.storage.Get(); }
    D3D12_GPU_VIRTUAL_ADDRESS Address() const { return active.address; }
    UINT64 AllocationSize() const { return active.size; }
    bool ShaderReadable() const override { return (desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0; }
    void GetDesc(D3D11_BUFFER_DESC* out) const { if (out) *out = desc; }
    UINT64 Generation() const { return generation; }
    HRESULT Transition(Recorder&, D3D12_RESOURCE_STATES);
    BYTE* ConstantData() const { return constants.get(); }
    void ConstantChanged() { batch = 0; }
    // Only immutable upload slices can bypass ConstantView. Native buffers
    // still require state transitions, even on a repeated bind.
    bool RecordedConstant(UINT64 openBatch, D3D12_CONSTANT_BUFFER_VIEW_DESC& view) const
    {
        if (!constants || !openBatch || batch != openBatch) return false;
        constexpr UINT mask = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT - 1;
        view.BufferLocation = constantAddress;
        view.SizeInBytes = (desc.ByteWidth + mask) & ~mask;
        return true;
    }
    HRESULT ConstantView(Recorder&, D3D12_CONSTANT_BUFFER_VIEW_DESC&);
    // Freeze the current stream allocation for a delayed draw. Static geometry shares its owner.
    HRESULT Capture(Buffer** out);

private:
    friend class Resources;
    friend class Context;
    // Called only on an open list for vertex, index or constant reads. The
    // batch pins this allocation. Copies and writes update access.current.
    HRESULT BindStreamOnList(Recorder& rec, D3D12_RESOURCE_STATES target)
    {
        if (batch == rec.Generation() && (access.current & target) == target) return S_OK;
        return Transition(rec, target);
    }
    explicit Buffer(const D3D11_BUFFER_DESC& d) : Resource(D3D11_RESOURCE_DIMENSION_BUFFER), desc(d) {}
    HRESULT Rename(Recorder&);
    struct Allocation
    {
        // Address and padded size follow the resource through capture and DISCARD.
        HRESULT Create(ID3D12Device*, const D3D11_BUFFER_DESC&);
        Microsoft::WRL::ComPtr<ID3D12Resource> storage;
        D3D12_GPU_VIRTUAL_ADDRESS address{};
        UINT64 size{};
        UINT64 busyUntil{};
    } active;
    std::vector<Allocation> spare;
    std::unique_ptr<BYTE[]> constants;
    D3D12_GPU_VIRTUAL_ADDRESS constantAddress{};
    D3D11_BUFFER_DESC desc;
    UINT64 generation{1}, batch{};
    detail::BufferAccess access;
};

class Image final : public Resource
{
public:
    ID3D12Resource* Native() const override { return texture.Get(); }
    native::Texture& Surface() { return texture; }
    bool ShaderReadable() const override { return (bind & D3D11_BIND_SHADER_RESOURCE) != 0; }
    UINT ComponentMapping() const { return mapping; }
    void GetDesc(D3D11_TEXTURE1D_DESC*) const;
    void GetDesc(D3D11_TEXTURE2D_DESC*) const;
    void GetDesc(D3D11_TEXTURE3D_DESC*) const;

private:
    friend class Resources;
    explicit Image(D3D11_RESOURCE_DIMENSION type) : Resource(type) {}
    native::Texture texture;
    D3D11_USAGE usage{};
    UINT bind{}, access{}, misc{}, mapping{D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
};

class Resources
{
public:
    explicit Resources(Recorder& owner) : recording(owner) {}
    Recorder& recording;
    HRESULT CreateBuffer(const D3D11_BUFFER_DESC*, const D3D11_SUBRESOURCE_DATA*, Buffer**);
    HRESULT CreateConstantShadow(UINT bytes, Buffer**);
    HRESULT CreateTexture1D(const D3D11_TEXTURE1D_DESC*, const D3D11_SUBRESOURCE_DATA*, Image**);
    HRESULT CreateTexture2D(const D3D11_TEXTURE2D_DESC*, const D3D11_SUBRESOURCE_DATA*, Image**);
    HRESULT CreateTexture3D(const D3D11_TEXTURE3D_DESC*, const D3D11_SUBRESOURCE_DATA*, Image**);
    HRESULT Attach(ID3D12Resource*, D3D12_RESOURCE_STATES, Image**);
    HRESULT Attach(native::Texture&&, Image**);
    HRESULT Import(native::Dds&&, Image**);
    HRESULT Map(Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*);
    HRESULT Unmap(Resource*, UINT);
    HRESULT CopyResource(Resource*, Resource*);
    HRESULT CopySubresourceRegion(Resource*, UINT, UINT, UINT, UINT, Resource*, UINT, const D3D11_BOX*);
    HRESULT UpdateSubresource(Resource*, UINT, const D3D11_BOX*, const void*, UINT, UINT);
    HRESULT ResolveSubresource(Resource*, UINT, Resource*, UINT, DXGI_FORMAT);

private:
    // Creation can run on model workers. Publish only after the independent
    // direct list is queued, so a scene discard cannot abandon initialization.
    std::mutex uploadMutex;
    native::Frames uploads;
    bool uploadsReady{};
    UINT uploadSlot{};
    HRESULT InitializeData(Resource*, const D3D11_SUBRESOURCE_DATA*, UINT count);
    HRESULT Write(native::Frames&, Resource*, UINT, const D3D11_BOX*, const void*, UINT, UINT);
    HRESULT CreateImage(D3D12_RESOURCE_DIMENSION, UINT width, UINT height, UINT layers, UINT mips,
        DXGI_FORMAT, DXGI_SAMPLE_DESC, D3D11_USAGE, UINT bind, UINT access, UINT misc,
        const D3D11_SUBRESOURCE_DATA*, Image**);
};
}
