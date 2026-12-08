#include "OverlayScene.h"
#include "Overlay.h"
#include "../Device.h"
#include "../Scene/Context.h"
#include "../Scene/Recorder.h"
#include <imgui.h>
#include <memory>

namespace dx12
{
namespace
{
struct SceneOverlay
{
    DXGI_FORMAT format{};
    native::Overlay overlay;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> target;
};
std::unique_ptr<SceneOverlay> sceneOverlay;
}

HRESULT CloseOverlay()
{
    if (!sceneOverlay) return S_OK;
    const HRESULT hr = WaitIdle();
    if (SUCCEEDED(hr)) sceneOverlay.reset();
    return hr;
}

HRESULT PrepareOverlay()
try
{
    const auto format = SceneFormat();
    if (sceneOverlay)
    {
        if (sceneOverlay->format == format) return S_OK;
        const HRESULT changed = sceneOverlay->overlay.SetFormat(Device(), format);
        if (SUCCEEDED(changed)) sceneOverlay->format = format;
        return changed;
    }
    if (!Device() || format == DXGI_FORMAT_UNKNOWN) return E_UNEXPECTED;
    auto next = std::make_unique<SceneOverlay>();
    next->format = format;
    const D3D12_DESCRIPTOR_HEAP_DESC desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1,
        D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    HRESULT hr = Device()->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&next->target));
    if (FAILED(hr)) return hr;
    hr = next->overlay.Initialize(Device(), format);
    if (FAILED(hr)) return hr;
    sceneOverlay = std::move(next);
    return S_OK;
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }

HRESULT RenderOverlay(ImDrawData* data)
{
    if (!data || !data->Valid || !data->CmdListsCount ||
        data->DisplaySize.x <= 0 || data->DisplaySize.y <= 0) return S_OK;
    if (!sceneOverlay || !SceneColor()) return E_UNEXPECTED;
    auto& rec = SceneContext()->Recording();
    HRESULT hr = rec.Begin();
    if (FAILED(hr)) return hr;
    // The atlas needs one SRV. Make room before recording any uploads or
    // invoking user callbacks, so the entire overlay is recorded exactly once.
    if (!rec.Bindings().HasResourceSlot())
    {
        hr = rec.RotateBindings();
        if (FAILED(hr)) return hr;
    }
    hr = SceneColor()->Surface().Transition(rec.Frames(), D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (FAILED(hr)) return hr;
    const auto target = sceneOverlay->target->GetCPUDescriptorHandleForHeapStart();
    Device()->CreateRenderTargetView(SceneColor()->Native(), nullptr, target);
    scene::Recorder::ExternalGraphics external(rec);
    return sceneOverlay->overlay.Record(rec.Frames(), rec.Bindings(), target, data);
}
}
