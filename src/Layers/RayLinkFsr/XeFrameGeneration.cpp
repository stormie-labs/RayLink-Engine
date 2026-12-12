#define NOMINMAX
#include "XeFrameGeneration.h"
#include "RuntimeLibrary.h"
#include "intel-sdk/inc/xell/xell_d3d12.h"
#include "intel-sdk/inc/xess_fg/xefg_swapchain_d3d12.h"
#include <wrl/client.h>
#include <cstring>

namespace RayLinkXe::Generation
{
namespace
{
template<typename T>
bool Bind(HMODULE module, T& function, const char* name)
{
    function = reinterpret_cast<T>(GetProcAddress(module, name));
    return function != nullptr;
}

struct Runtime
{
    HMODULE fg{}, ll{};
    decltype(&xefgSwapChainD3D12CreateContext) create{};
    decltype(&xefgSwapChainD3D12InitFromSwapChainDesc) init{};
    decltype(&xefgSwapChainD3D12GetSwapChainPtr) getSwap{};
    decltype(&xefgSwapChainSetLatencyReduction) setLatency{};
    decltype(&xefgSwapChainTagFrameConstants) constants{};
    decltype(&xefgSwapChainD3D12TagFrameResource) resource{};
    decltype(&xefgSwapChainSetEnabled) setEnabled{};
    decltype(&xefgSwapChainSetPresentId) presentId{};
    decltype(&xefgSwapChainGetLastPresentStatus) presentStatus{};
    decltype(&xefgSwapChainDestroy) destroy{};
    decltype(&xellD3D12CreateContext) createLatency{};
    decltype(&xellSetSleepMode) sleepMode{};
    decltype(&xellSleep) sleep{};
    decltype(&xellAddMarkerData) marker{};
    decltype(&xellDestroyContext) destroyLatency{};

    void Unload()
    {
        if (fg) FreeLibrary(fg);
        if (ll) FreeLibrary(ll);
        *this = {};
    }

    bool Load()
    {
        if (fg) return true;
        ll = RayLinkFsr::LoadAdjacentRuntime(this, L"libxell.dll");
        if (!ll) return false;
        fg = RayLinkFsr::LoadAdjacentRuntime(this, L"libxess_fg.dll");
        if (fg &&
            Bind(fg, create, "xefgSwapChainD3D12CreateContext") &&
            Bind(fg, init, "xefgSwapChainD3D12InitFromSwapChainDesc") &&
            Bind(fg, getSwap, "xefgSwapChainD3D12GetSwapChainPtr") &&
            Bind(fg, setLatency, "xefgSwapChainSetLatencyReduction") &&
            Bind(fg, constants, "xefgSwapChainTagFrameConstants") &&
            Bind(fg, resource, "xefgSwapChainD3D12TagFrameResource") &&
            Bind(fg, setEnabled, "xefgSwapChainSetEnabled") &&
            Bind(fg, presentId, "xefgSwapChainSetPresentId") &&
            Bind(fg, presentStatus, "xefgSwapChainGetLastPresentStatus") &&
            Bind(fg, destroy, "xefgSwapChainDestroy") &&
            Bind(ll, createLatency, "xellD3D12CreateContext") &&
            Bind(ll, sleepMode, "xellSetSleepMode") &&
            Bind(ll, sleep, "xellSleep") &&
            Bind(ll, marker, "xellAddMarkerData") &&
            Bind(ll, destroyLatency, "xellDestroyContext"))
            return true;
        Unload();
        return false;
    }
};

Runtime api;
xefg_swapchain_handle_t context{};
xell_context_handle_t latency{};
ID3D12CommandQueue* queue{};
uint32_t frameId{};
bool frameOpen{}, simulating{}, rendering{}, ready{}, enabled{};

HRESULT Enable(bool value)
{
    if (enabled == value) return S_OK;
    if (api.setEnabled(context, value) < 0) return E_FAIL;
    enabled = value;
    return S_OK;
}

bool Mark(xell_latency_marker_type_t marker)
{
    return api.marker(latency, frameId, marker) == XELL_RESULT_SUCCESS;
}

bool TagTexture(ID3D12GraphicsCommandList* list, xefg_swapchain_resource_type_t type,
    ID3D12Resource* resource, unsigned width, unsigned height)
{
    xefg_swapchain_d3d12_resource_data_t data{};
    data.type = type;
    data.validity = XEFG_SWAPCHAIN_RV_ONLY_NOW;
    data.resourceSize = {width, height};
    data.pResource = resource;
    data.incomingState = D3D12_RESOURCE_STATE_COPY_SOURCE;
    return api.resource(context, list, frameId, &data) >= 0;
}
}

bool Available(ID3D12Device* device)
{
    if (!device || !api.Load()) return false;
    if (context) return queue != nullptr;
    xefg_swapchain_handle_t candidate{};
    const auto supported = api.create(device, &candidate);
    if (candidate && api.destroy(candidate) < 0)
    {
        context = candidate;
        return false;
    }
    return supported >= 0;
}

HRESULT CreateSwapChain(IDXGIFactory2* factory, HWND window, const DXGI_SWAP_CHAIN_DESC1& desc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen, ID3D12CommandQueue* direct, IDXGISwapChain4** out)
{
    if (!out) return E_POINTER;
    *out = nullptr;
    if (context || latency || !factory || !window || !direct ||
        desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM || !api.Load())
        return S_FALSE;
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    if (FAILED(direct->GetDevice(IID_PPV_ARGS(&device)))) return S_FALSE;
    xell_sleep_params_t sleep{};
    sleep.bLowLatencyMode = true;
    xefg_swapchain_d3d12_init_params_t init{};
    init.maxInterpolatedFrames = 1;
    init.uiMode = XEFG_SWAPCHAIN_UI_MODE_BACKBUFFER_HUDLESS;
    if (api.create(device.Get(), &context) < 0 ||
        api.createLatency(device.Get(), &latency) != XELL_RESULT_SUCCESS ||
        api.sleepMode(latency, &sleep) != XELL_RESULT_SUCCESS ||
        api.setLatency(context, latency) < 0 ||
        api.init(context, window, &desc, fullscreen, direct, factory, &init) < 0 ||
        api.getSwap(context, IID_PPV_ARGS(out)) < 0 || !*out)
    {
        if (*out) { (*out)->Release(); *out = nullptr; }
        return FAILED(Shutdown()) ? E_FAIL : S_FALSE;
    }
    queue = direct;
    return S_OK;
}

bool UsesQueue(ID3D12CommandQueue* value)
{
    return queue && value == queue;
}

void SimulationStart()
{
    if (!queue) return;
    ready = rendering = false;
    if (++frameId == 0) ++frameId;
    frameOpen = simulating = api.sleep(latency, frameId) == XELL_RESULT_SUCCESS && Mark(XELL_SIMULATION_START);
}

void SimulationEnd()
{
    if (!simulating) return;
    simulating = false;
    frameOpen = Mark(XELL_SIMULATION_END);
}

void RenderStart()
{
    if (!queue || rendering) return;
    if (!frameOpen) SimulationStart();
    SimulationEnd();
    rendering = frameOpen && Mark(XELL_RENDERSUBMIT_START);
}

bool Tag(const RayLinkFsr::NativeFrame& frame)
{
    ready = false;
    if (!rendering || !frame.list || !frame.current) return false;
    xefg_swapchain_frame_constant_data_t data{};
    std::memcpy(data.viewMatrix, frame.current->view, sizeof(data.viewMatrix));
    std::memcpy(data.projectionMatrix, frame.current->projection, sizeof(data.projectionMatrix));
    data.jitterOffsetX = frame.jitterX;
    data.jitterOffsetY = frame.jitterY;
    data.motionVectorScaleX = static_cast<float>(frame.renderWidth);
    data.motionVectorScaleY = static_cast<float>(frame.renderHeight);
    data.resetHistory = frame.reset;
    data.frameRenderTime = frame.current->milliseconds;
    ready = api.constants(context, frameId, &data) >= 0 &&
        TagTexture(frame.list, XEFG_SWAPCHAIN_RES_DEPTH, frame.depth, frame.renderWidth, frame.renderHeight) &&
        TagTexture(frame.list, XEFG_SWAPCHAIN_RES_MOTION_VECTOR, frame.motion, frame.renderWidth, frame.renderHeight) &&
        TagTexture(frame.list, XEFG_SWAPCHAIN_RES_HUDLESS_COLOR, frame.output, frame.displayWidth, frame.displayHeight);
    return ready;
}

HRESULT PresentStart(UINT flags)
{
    if (!queue || (flags & DXGI_PRESENT_TEST)) return S_OK;
    if (!rendering) RenderStart();
    if (!rendering || !Mark(XELL_RENDERSUBMIT_END) || !Mark(XELL_PRESENT_START) ||
        api.presentId(context, frameId) < 0)
    {
        frameOpen = rendering = ready = false;
        return Enable(false);
    }
    rendering = false;
    return Enable(ready);
}

unsigned PresentEnd(HRESULT status, UINT flags)
{
    if (!queue || (flags & DXGI_PRESENT_TEST)) return 0;
    if (frameOpen) Mark(XELL_PRESENT_END);
    frameOpen = ready = rendering = false;
    xefg_swapchain_present_status_t present{};
    if (status != S_OK || !enabled || api.presentStatus(context, &present) < 0 ||
        !present.isFrameGenEnabled || present.frameGenResult < 0 || present.framesPresented <= 1)
        return 0;
    return present.framesPresented - 1;
}

HRESULT Suspend()
{
    ready = false;
    return Enable(false);
}

HRESULT Shutdown()
{
    if (FAILED(Suspend())) return E_FAIL;
    if (context && api.destroy(context) < 0) return E_FAIL;
    context = nullptr;
    queue = nullptr;
    if (latency && api.destroyLatency(latency) != XELL_RESULT_SUCCESS) return E_FAIL;
    latency = nullptr;
    frameId = 0;
    frameOpen = simulating = rendering = false;
    api.Unload();
    return S_OK;
}
}
