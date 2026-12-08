#pragma once
#include "Draw.h"
#include "Texture.h"

struct ImGuiContext;
struct ImDrawData;

namespace dx12::native
{
class Overlay final
{
public:
    Overlay() = default;
    ~Overlay();
    Overlay(const Overlay&) = delete;
    Overlay& operator=(const Overlay&) = delete;

    // Keep the owning ImGui context current through initialization, recording and
    // destruction. Initialize after adding fonts and before the first NewFrame.
    // Recreate for an atlas or device change. Size changes need no reset.
    HRESULT Initialize(ID3D12Device*, DXGI_FORMAT targetFormat);
    // Can run inside an ImGui frame. Failure preserves the previous pipeline.
    HRESULT SetFormat(ID3D12Device*, DXGI_FORMAT targetFormat);

    // Caller owns target state and retains target and slot bindings through the fence.
    // Rebind graphics state after this pass. Discard the recording on failure.
    // Only Fonts->TexID is supported. Other IDs skip that command and return S_FALSE.
    HRESULT Record(Frames&, Bindings&, D3D12_CPU_DESCRIPTOR_HANDLE rtv, ImDrawData*);

private:
    ImGuiContext* context{};
    Draw draw;
    Texture atlas;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> view;
};
}
