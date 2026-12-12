#pragma once
#include <d3d12.h>
#include <wrl/client.h>
#include <vector>
#include <memory>

namespace dx12::native
{
class Frames;
struct TextureUpload
{
    const void* data;
    size_t bytes, rowPitch, slicePitch;
};

namespace detail
{
// Stable across Texture moves and reattachment. Reuse snapshot capacity across frames.
struct TextureStates
{
    D3D12_RESOURCE_DESC description{};
    std::vector<D3D12_RESOURCE_STATES> current, saved;
    Frames* owner{};
    bool uniform = true; // False means a whole-image transition must inspect the individual states.
};
}

class Texture
{
public:
    Texture() = default;
    Texture(const Texture&) = delete;
    Texture& operator=(const Texture&) = delete;
    Texture(Texture&&) noexcept = default;
    Texture& operator=(Texture&&) noexcept = default;

    HRESULT Create(ID3D12Device*, const D3D12_RESOURCE_DESC&, D3D12_RESOURCE_STATES initial,
        const D3D12_CLEAR_VALUE* clear = nullptr);
    HRESULT Attach(ID3D12Resource*, D3D12_RESOURCE_STATES initial);
    ID3D12Resource* Get() const { return resource.Get(); }

    // Valid while attached. The driver resolves implicit dimensions at creation.
    const D3D12_RESOURCE_DESC& Description() const { return tracked->description; }

    // Reports the recording state, or the last submitted state outside recording.
    bool IsInState(UINT index, D3D12_RESOURCE_STATES expected) const
    {
        return tracked && index < tracked->current.size() && tracked->current[index] == expected;
    }

    // The recording already owns the resource through its fence. A state
    // match alone is insufficient on first use, after discard or on another list.
    bool RecordedIn(const Frames& frames, D3D12_RESOURCE_STATES expected) const
    {
        return tracked && tracked->owner == &frames && tracked->uniform && tracked->current.front() == expected;
    }

    // Frames restores tracked states if recording is abandoned before execution.
    // One owner records in submission order. External barriers must stay in sync.
    HRESULT Transition(Frames&, D3D12_RESOURCE_STATES target,
        UINT subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES);

    // Frames retains both resources through the fence. Keep readback staging for ReadPixels.
    // The selected subresource remains COPY_DEST after Upload, COPY_SOURCE after Readback.
    // Pitches are bytes. One-row input may omit row pitch. Slice pitch is used
    // for volume images, with zero selecting row pitch times footprint row count.
    HRESULT Upload(Frames&, UINT subresource, const void* data,
        size_t bytes, size_t rowPitch, size_t slicePitch, ID3D12Resource** staging);
    // Upload every subresource in native order using one retained staging buffer.
    // All pitches and lengths are checked before recording any copies.
    HRESULT UploadAll(Frames&, const TextureUpload*, UINT count);
    HRESULT Readback(Frames&, UINT subresource, ID3D12Resource** staging);
    // After fence completion, pass the original texture's resolved GetDesc() and subresource.
    static HRESULT ReadPixels(ID3D12Resource* staging, const D3D12_RESOURCE_DESC& source,
        UINT subresource, void* data, size_t bytes, size_t rowPitch, size_t slicePitch);

private:
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    std::shared_ptr<detail::TextureStates> tracked;
};
}
