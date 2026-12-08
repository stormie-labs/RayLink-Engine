#include "Resources.h"
#include <new>

namespace dx12::scene
{
namespace
{
constexpr UINT alignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
constexpr UINT registerBytes = 4 * sizeof(float);
constexpr UINT maximum = D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * registerBytes;
}

HRESULT Resources::CreateConstantShadow(UINT bytes, Buffer** out)
try
{
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!bytes || bytes > maximum || bytes % registerBytes) return E_INVALIDARG;
    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = bytes;
    desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    Microsoft::WRL::ComPtr<Buffer> buffer;
    buffer.Attach(new Buffer(desc));
    buffer->constants = std::make_unique<BYTE[]>(bytes);
    *out = buffer.Detach();
    return S_OK;
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }

HRESULT Buffer::ConstantView(Recorder& rec, D3D12_CONSTANT_BUFFER_VIEW_DESC& view)
{
    view = {};
    if (!rec.List() || !(desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER) ||
        !desc.ByteWidth || desc.ByteWidth > maximum) return E_INVALIDARG;
    const UINT size = (desc.ByteWidth + alignment - 1) & ~(alignment - 1);
    if (!constants)
    {
        if (!Native() || size > Native()->GetDesc().Width) return E_INVALIDARG;
        const HRESULT hr = Transition(rec, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        if (FAILED(hr)) return hr;
        view = {Native()->GetGPUVirtualAddress(), size};
        return S_OK;
    }

    // Bindings owns immutable, zero-padded slices until the frame fence retires.
    // A heap rollover or discard begins another batch even for an unchanged shadow.
    if (batch != rec.Generation())
    {
        const HRESULT hr = rec.Bindings().Upload(constants.get(), desc.ByteWidth, alignment, &constantAddress);
        if (FAILED(hr)) return hr;
        batch = rec.Generation();
    }
    view = {constantAddress, size};
    return S_OK;
}
}
