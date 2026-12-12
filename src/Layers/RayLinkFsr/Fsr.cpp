#define NOMINMAX
#include "Fsr.h"
#include "RuntimeLibrary.h"
#include "Settings.h"
#include "Temporal.h"
#include "SkinMotion.h"
#include "Motion.h"
#include "../xrRenderDX12/Native/Frames.h"
#include <climits>
#include <chrono>
#ifdef RAYLINK_NVIDIA
#include "../RayLinkNv/Nvidia.h"
#endif
#ifdef RAYLINK_INTEL
#include "XeSS.h"
#include "XeFrameGeneration.h"
#endif
#include "../xrRenderDX12/Scene/Context.h"
#include <d3dcompiler.h>
#include <DirectXMath.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <string>
#include <memory>
#include "sdk/ffx-api/include/ffx_api/dx12/ffx_api_dx12.h"
#include "sdk/ffx-api/include/ffx_api/ffx_framegeneration.h"
#include "sdk/ffx-api/include/ffx_api/ffx_upscale.h"

#pragma comment(lib, "d3dcompiler.lib")

namespace RayLinkFsr
{
using Microsoft::WRL::ComPtr;
using namespace DirectX;
using namespace dx12::scene;

namespace
{
struct Api
{
    HMODULE module{};
    PfnFfxCreateContext create{};
    PfnFfxDestroyContext destroy{};
    PfnFfxConfigure configure{};
    PfnFfxDispatch dispatch{};
    PfnFfxQuery query{};

    bool load()
    {
        if (module) return true;
        module = LoadAdjacentRuntime(this, L"amd_fidelityfx_dx12.dll");
        if (!module) return false;
        create = reinterpret_cast<PfnFfxCreateContext>(GetProcAddress(module, "ffxCreateContext"));
        destroy = reinterpret_cast<PfnFfxDestroyContext>(GetProcAddress(module, "ffxDestroyContext"));
        configure = reinterpret_cast<PfnFfxConfigure>(GetProcAddress(module, "ffxConfigure"));
        dispatch = reinterpret_cast<PfnFfxDispatch>(GetProcAddress(module, "ffxDispatch"));
        query = reinterpret_cast<PfnFfxQuery>(GetProcAddress(module, "ffxQuery"));
        if (create && destroy && configure && dispatch && query) return true;
        FreeLibrary(module);
        *this = {};
        return false;
    }
    bool drop(ffxContext& context)
    {
        auto handle = context;
        if (handle && destroy(&handle, nullptr) != FFX_API_RETURN_OK) return false;
        context = nullptr;
        return true;
    }
} api;

ffxContext proxy{};
ID3D12CommandQueue* proxyQueue{}; // Borrowed for the proxy lifetime.
IDXGISwapChain4* swap{}; // borrowed from the renderer, also retained by the proxy context
std::atomic_bool callbackFailed{};
std::atomic<UINT64> generated{};
constexpr auto readState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
constexpr UINT temporalSlots = 3;
struct State
{
    Log log{};
    HRESULT fault = S_OK;
    bool bound{};
    double pendingDrainMs{};
    ffxContext upscale{}, generate{};
    FfxApiDimensions2D size{}, display{};
    FfxApiFloatCoords2D jitter{};
    int phases{}, sample{};
    UINT64 frame{};
    Camera previous{}, current{};
    bool reset{}, history{}, submitted{}, failed{}, generationFailed{};
    bool nvidia{}, nvUpscale{}, nvGenerate{}, xeUpscale{}, xeGenerate{};
    float skippedMilliseconds{};
    std::unique_ptr<Context> effects, skinContext;
    ComPtr<Image> depth, skin;
    ComPtr<RenderTargetView> rtv;
    ComPtr<DepthStencilView> dsv;
    ComPtr<ShaderResourceView> colorView, depthView;
    Motion prepareMotion;
    ComPtr<VertexShader> vertex;
    ComPtr<PixelShader> pixel, depthPixel;
    ComPtr<DepthStencilState> writeDepth;
    ComPtr<SamplerState> linear;
    ComPtr<Image> input, z, motion, output;
    ID3D12CommandQueue* queue{};
    std::unique_ptr<dx12::native::Frames> frames;
};

// The proxy borrows an address inside this state. Explicit shutdown releases all
// COM objects. On a terminal SDK failure keep the storage valid through process exit.
struct ReleaseState
{
    void operator()(State* value) const
    {
        if (!value->bound && SUCCEEDED(value->fault)) delete value;
    }
};
std::unique_ptr<State, ReleaseState> storage(new State{});
State& s = *storage;

HRESULT block(const char* message)
{
    if (s.log) s.log(message);
    return s.fault = E_FAIL;
}

bool ok(HRESULT result, const char* operation)
{
    if (SUCCEEDED(result)) return true;
    if (s.log) s.log(operation);
    return false;
}
#define CHECK_DX(call) if (!ok((call), #call)) return false

bool texture(Context* device, ComPtr<Image>& image, FfxApiDimensions2D size, DXGI_FORMAT format, UINT bind)
{
    const D3D11_TEXTURE2D_DESC d{size.width, size.height, 1, 1, format, {1,0}, D3D11_USAGE_DEFAULT, bind, 0, 0};
    CHECK_DX(device->CreateTexture2D(&d, nullptr, &image));
    return true;
}

bool makeShaders(Context* device)
{
    static constexpr char source[] =
#include "Temporal.hlsl.inl"
    ;
    auto compile = [&](const char* entry, const char* profile, ID3DBlob** blob)
    {
        ComPtr<ID3DBlob> errors;
        auto result = D3DCompile(source, sizeof(source)-1, "RayLink temporal inputs", nullptr, nullptr, entry, profile,
            D3DCOMPILE_ENABLE_STRICTNESS, 0, blob, &errors);
        if (FAILED(result) && errors) s.log(static_cast<const char*>(errors->GetBufferPointer()));
        return result;
    };
    ComPtr<ID3DBlob> vs, ps;
    CHECK_DX(compile("fullscreenVertex", "vs_5_0", &vs));
    CHECK_DX(compile("scale", "ps_5_0", &ps));
    CHECK_DX(device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &s.vertex));
    CHECK_DX(device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &s.pixel));
    ComPtr<ID3DBlob> depthCode;
    CHECK_DX(compile("restoreDepth", "ps_5_0", &depthCode));
    CHECK_DX(device->CreatePixelShader(depthCode->GetBufferPointer(), depthCode->GetBufferSize(), nullptr, &s.depthPixel));
    D3D11_DEPTH_STENCIL_DESC depth{};
    depth.DepthEnable = TRUE;
    depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    depth.DepthFunc = D3D11_COMPARISON_ALWAYS;
    CHECK_DX(device->CreateDepthStencilState(&depth, &s.writeDepth));
    D3D11_SAMPLER_DESC sampler{};
    sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sampler.MaxLOD = D3D11_FLOAT32_MAX;
    CHECK_DX(device->CreateSamplerState(&sampler, &s.linear));
    return true;
}

bool resources(Context* device, ID3D12Device* native)
{
    constexpr UINT color = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    constexpr UINT depthFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
    constexpr UINT uav = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    if (!texture(device, s.input, s.size, DXGI_FORMAT_R8G8B8A8_UNORM, color) ||
        !texture(device, s.depth, s.size, DXGI_FORMAT_R24G8_TYPELESS, depthFlags) ||
        !texture(device, s.z, s.size, DXGI_FORMAT_R32_FLOAT, uav) ||
        !texture(device, s.motion, s.size, DXGI_FORMAT_R16G16_FLOAT, uav)) return false;
    if (!s.upscale && !s.nvUpscale && !s.xeUpscale) s.output = s.input;
    else if (!texture(device, s.output, s.display, DXGI_FORMAT_R8G8B8A8_UNORM, uav)) return false;
    s.skinContext = std::make_unique<Context>(device->Recording());
    if (FAILED(s.skinContext->Initialize()) ||
        !texture(device, s.skin, s.size, DXGI_FORMAT_R16G16_FLOAT, color) ||
        !SkinMotion::Create(s.skinContext.get(), s.skin.Get(), s.log))
    {
        s.skin.Reset();
        s.skinContext.reset();
        s.log("Character motion unavailable. Using camera motion");
    }
    CHECK_DX(s.prepareMotion.Initialize(native, s.depth->Native(), s.skin ? s.skin->Native() : nullptr,
        s.z->Native(), s.motion->Native(), s.log));
    CHECK_DX(device->CreateRenderTargetView(s.input.Get(), nullptr, &s.rtv));
    CHECK_DX(device->CreateShaderResourceView(s.input.Get(), nullptr, &s.colorView));
    D3D11_DEPTH_STENCIL_VIEW_DESC depth{};
    depth.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    depth.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    CHECK_DX(device->CreateDepthStencilView(s.depth.Get(), &depth, &s.dsv));
    D3D11_SHADER_RESOURCE_VIEW_DESC view{};
    view.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    view.Texture2D.MipLevels = 1;
    CHECK_DX(device->CreateShaderResourceView(s.depth.Get(), &view, &s.depthView));
    auto frames = std::make_unique<dx12::native::Frames>();
    CHECK_DX(frames->Initialize(native, s.queue, temporalSlots));
    s.frames = std::move(frames);
    return makeShaders(device);
}

bool spatial(RenderTargetView* target)
{
    auto* ctx = s.effects.get();
    ctx->ClearState();
    D3D11_VIEWPORT viewport{0, 0, float(s.display.width), float(s.display.height), 0, 1};
    ctx->RSSetViewports(1, &viewport);
    ctx->OMSetRenderTargets(1, &target, nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(s.vertex.Get(), nullptr, 0);
    ctx->PSSetShader(s.pixel.Get(), nullptr, 0);
    ctx->PSSetShaderResources(1, 1, s.colorView.GetAddressOf());
    ctx->PSSetSamplers(0, 1, s.linear.GetAddressOf());
    ctx->Draw(3, 0);
    ctx->ClearState();
    return ok(ctx->Status(), "Temporal fullscreen draw failed");
}

// The viewport's far edge stays inside D3D12_VIEWPORT_BOUNDS_MAX.
constexpr float kViewportBound = 32767.f;
}

bool StretchCentred(ShaderResourceView* source, RenderTargetView* target, unsigned width, unsigned height, float scale)
{
    if (FAILED(s.fault) || !s.effects || !source || !target || !width || !height || !(scale > 0.f)) return false;
    // A view bigger than the target is cropped to it: past the viewport bounds the scale stops at the bound.
    const float largest = float(width > height ? width : height);
    scale = (std::min)(scale, 2.f * kViewportBound / largest - 1.f);
    const float w = float(width) * scale, h = float(height) * scale;
    auto* ctx = s.effects.get();
    ctx->ClearState();
    D3D11_VIEWPORT viewport{(float(width) - w) * 0.5f, (float(height) - h) * 0.5f, w, h, 0, 1};
    ctx->RSSetViewports(1, &viewport);
    ctx->OMSetRenderTargets(1, &target, nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(s.vertex.Get(), nullptr, 0);
    ctx->PSSetShader(s.pixel.Get(), nullptr, 0);
    ctx->PSSetShaderResources(1, 1, &source);
    ctx->PSSetSamplers(0, 1, s.linear.GetAddressOf());
    ctx->Draw(3, 0);
    ctx->ClearState();
    return ok(ctx->Status(), "Centred stretch failed");
}

namespace
{
MotionCamera cameraInputs()
{
    auto* skin = SkinMotion::Finish();
    XMFLOAT4X4 now, old;
    memcpy(&now, s.current.viewProjection, sizeof(now));
    memcpy(&old, s.previous.viewProjection, sizeof(old));
    MotionCamera data{};
    XMStoreFloat4x4(&data.currentToPrevious, s.reset ? XMMatrixIdentity() :
        XMMatrixInverse(nullptr, XMLoadFloat4x4(&now)) * XMLoadFloat4x4(&old));
    data.jitterX = s.jitter.x;
    data.jitterY = s.jitter.y;
    data.hasSkin = skin != nullptr;
    return data;
}

// Submit the scene before opening the provider list on the same direct queue.
// SDK commands restore readState and can be discarded without losing scene draws.
bool finishScene()
{
    auto& rec = s.effects->Recording();
    CHECK_DX(rec.Begin());
    for (auto* image : {s.input.Get(), s.depth.Get(), s.skin.Get(), s.z.Get(), s.motion.Get(), s.output.Get()})
    {
        if (image) { CHECK_DX(image->Surface().Transition(rec.Frames(), readState)); }
    }
    CHECK_DX(rec.Submit(false));
    return true;
}

void transition(D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {s.output->Native(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
    s.frames->List()->ResourceBarrier(1, &b);
}

template<class T>
void common(T& desc)
{
    desc.commandList = s.frames->List();
    desc.renderSize = s.size;
    desc.jitterOffset = s.jitter;
    desc.motionVectorScale = {float(s.size.width), float(s.size.height)};
    desc.depth = ffxApiGetResourceDX12(s.z->Native());
    desc.motionVectors = ffxApiGetResourceDX12(s.motion->Native());
    desc.frameTimeDelta = std::clamp(s.current.milliseconds, 0.1f, 1000.f);
    desc.cameraNear = s.current.nearPlane;
    desc.cameraFar = s.current.farPlane;
    desc.cameraFovAngleVertical = s.current.verticalFov;
    desc.viewSpaceToMetersFactor = 1.f;
}

bool upscale()
{
    ffxDispatchDescUpscale d{};
    d.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    common(d);
    d.color = ffxApiGetResourceDX12(s.input->Native());
    d.output = ffxApiGetResourceDX12(s.output->Native(), FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
    d.upscaleSize = s.display;
    d.reset = s.reset;
    d.flags = FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB;
    d.preExposure = 1.f;
    d.sharpness = std::clamp(sharpness, 0.f, 1.f);
    d.enableSharpening = d.sharpness > 0;
    transition(readState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    const auto result = api.dispatch(&s.upscale, &d.header);
    transition(D3D12_RESOURCE_STATE_UNORDERED_ACCESS, readState);
    return result == FFX_API_RETURN_OK;
}

int micros(double ms)
{
    return static_cast<int>(std::clamp(ms * 1000.0, 0.0, double(INT_MAX)));
}

bool waitForPresents()
{
    if (!proxy) return true;
    ffxDispatchDescFrameGenerationSwapChainWaitForPresentsDX12 wait{};
    wait.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WAIT_FOR_PRESENTS_DX12;
    const auto start = std::chrono::steady_clock::now();
    const auto result = api.dispatch(&proxy, &wait.header);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    s.pendingDrainMs += std::chrono::duration<double, std::milli>(elapsed).count();
    if (result == FFX_API_RETURN_OK) return true;
    block("AMD presentation drain failed. Retaining temporal resources");
    return false;
}

ffxReturnCode_t generate(ffxDispatchDescFrameGeneration* params, void* context)
{
    const auto result = api.dispatch(static_cast<ffxContext*>(context), &params->header);
    if (result != FFX_API_RETURN_OK) callbackFailed.store(true);
    else generated.fetch_add(params->numGeneratedFrames);
    return result;
}

bool configure(bool enabled)
{
    if (!s.generate) return !enabled;
    ffxConfigureDescFrameGeneration cfg{};
    cfg.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    cfg.swapChain = swap;
    cfg.frameID = s.frame;
    // Interpolation reads HUD-less color on the same direct queue as the next
    // scene write. Async interpolation would require separate color images.
    cfg.allowAsyncWorkloads = false;
    cfg.frameGenerationEnabled = enabled;
    if (enabled)
    {
        // Even a failed enable can have handed pointers to the proxy.
        s.bound = true;
        cfg.generationRect = {0, 0, int(s.display.width), int(s.display.height)};
        cfg.frameGenerationCallback = generate;
        cfg.frameGenerationCallbackUserContext = &s.generate;
        cfg.HUDLessColor = ffxApiGetResourceDX12(s.output->Native());
    }
    return api.configure(&s.generate, &cfg.header) == FFX_API_RETURN_OK;
}

HRESULT disableGeneration(bool drainEvenIfDetached = false)
{
    if ((s.bound || drainEvenIfDetached) && !waitForPresents()) return s.fault;
    if (s.bound)
    {
        if (!configure(false)) return block("AMD proxy did not detach the generation callback");
        if (!waitForPresents()) return s.fault;
        s.bound = false;
    }
#ifdef RAYLINK_NVIDIA
    if (s.nvidia && FAILED(RayLinkNv::SuspendTemporal())) return block("NVIDIA generation suspension failed");
#endif
#ifdef RAYLINK_INTEL
    if (s.xeGenerate && FAILED(RayLinkXe::Generation::Suspend())) return block("XeSS frame generation suspension failed");
#endif
    generationActive = Off;
    return S_OK;
}

bool prepare()
{
    ffxDispatchDescFrameGenerationPrepareCameraInfo camera{};
    camera.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_CAMERAINFO;
    memcpy(camera.cameraPosition, s.current.position, sizeof(camera.cameraPosition));
    memcpy(camera.cameraUp, s.current.up, sizeof(camera.cameraUp));
    memcpy(camera.cameraRight, s.current.right, sizeof(camera.cameraRight));
    memcpy(camera.cameraForward, s.current.forward, sizeof(camera.cameraForward));
    ffxDispatchDescFrameGenerationPrepare d{};
    d.header = {FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE, &camera.header};
    common(d);
    d.frameID = s.frame;
    if (!configure(true)) return false;
    generationActive = Fsr;
    return api.dispatch(&s.generate, &d.header) == FFX_API_RETURN_OK;
}

#if defined(RAYLINK_NVIDIA) || defined(RAYLINK_INTEL)
NativeFrame nativeFrame(bool up, bool generateFrames)
{
    return {s.frames->List(), s.input->Native(), s.z->Native(), s.motion->Native(),
        s.output->Native(), &s.current, s.reset ? &s.current : &s.previous, s.jitter.x, s.jitter.y,
        s.reset, up, generateFrames, s.size.width, s.size.height, s.display.width, s.display.height};
}

int nativeJitterPhases()
{
    const float ratio = float(s.display.width) / float(s.size.width);
    return int(std::ceil(8.f * ratio * ratio));
}
#endif

#ifdef RAYLINK_INTEL
bool tagXeFrame()
{
    for (auto* image : {s.z.Get(), s.motion.Get(), s.output.Get()})
    {
        CHECK_DX(image->Surface().Transition(*s.frames, D3D12_RESOURCE_STATE_COPY_SOURCE));
    }
    if (!RayLinkXe::Generation::Tag(nativeFrame(s.xeUpscale, true)))
    {
        s.log("XeSS frame inputs rejected. Continuing with real frames");
        s.generationFailed = true;
        if (FAILED(RayLinkXe::Generation::Suspend()))
        {
            block("XeSS frame generation suspension failed");
            return false;
        }
    }
    for (auto* image : {s.z.Get(), s.motion.Get(), s.output.Get()})
    {
        CHECK_DX(image->Surface().Transition(*s.frames, readState));
    }
    return true;
}
#endif

bool recordEffects()
{
#ifdef RAYLINK_NVIDIA
    if (s.nvidia)
    {
        if (!RayLinkNv::DispatchTemporal(nativeFrame(s.nvUpscale, s.nvGenerate))) return false;
        generationActive = RayLinkNv::GenerationActive() ? Dlss : Off;
        return true;
    }
#endif
#ifdef RAYLINK_INTEL
    if (s.xeUpscale)
    {
        transition(readState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        const bool ok = RayLinkXe::Dispatch(nativeFrame(true, false));
        transition(D3D12_RESOURCE_STATE_UNORDERED_ACCESS, readState);
        if (!ok) return false;
    }
    if (s.xeGenerate && !s.generationFailed) return tagXeFrame();
#endif
    if (s.upscale && !upscale()) return false;
    if (s.generate && !s.generationFailed && !s.reset)
    {
        if (callbackFailed.exchange(false) || !prepare())
        {
            s.log("Frame generation failed, continuing with real frames");
            s.generationFailed = true;
            return SUCCEEDED(disableGeneration());
        }
    }
    else if (FAILED(disableGeneration())) return false;
    return true;
}

bool dispatch(RenderTargetView* display)
{
    const auto camera = cameraInputs();
    if (!finishScene()) return false;
    CHECK_DX(s.frames->Begin(static_cast<UINT>(s.frame % temporalSlots)));
    temporalGpuUs = micros(s.frames->LastGpuMs());
    temporalWaitUs = micros(s.frames->LastWaitMs());
    s.prepareMotion.Record(s.frames->List(), camera);
    if (!recordEffects())
    {
        if (FAILED(s.frames->Discard())) block("Failed to discard temporal commands");
        return false;
    }
    if (FAILED(s.frames->Submit()))
    {
        block("Temporal queue submission failed");
        return false;
    }
    CHECK_DX(s.effects->CopyResource(display->Target(), s.output.Get()));
    // Presentation borrows the HUD-less output in the provider's declared state.
    CHECK_DX(s.output->Surface().Transition(s.effects->Recording().Frames(), readState));
    return true;
}

bool hardwareAdapter(ID3D12Device* device)
{
    // WARP can create the SDK context but faults when executing the upscale list.
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter1> adapter;
    DXGI_ADAPTER_DESC1 desc{};
    return SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) &&
        SUCCEEDED(factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&adapter))) &&
        SUCCEEDED(adapter->GetDesc1(&desc)) && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE);
}

bool createUpscale(ffxCreateBackendDX12Desc& backend)
{
    ffxCreateContextDescUpscale create{};
    create.header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, &backend.header};
    create.maxRenderSize = create.maxUpscaleSize = s.display;
    create.flags = FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE;
    if (api.create(&s.upscale, &create.header, nullptr)) return false;
    ffxQueryDescUpscaleGetRenderResolutionFromQualityMode size{};
    size.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETRENDERRESOLUTIONFROMQUALITYMODE;
    size.displayWidth = s.display.width;
    size.displayHeight = s.display.height;
    size.qualityMode = quality;
    size.pOutRenderWidth = &s.size.width;
    size.pOutRenderHeight = &s.size.height;
    if (api.query(&s.upscale, &size.header) || !s.size.width || !s.size.height ||
        s.size.width > s.display.width || s.size.height > s.display.height) return false;
    ffxQueryDescUpscaleGetJitterPhaseCount phases{};
    phases.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT;
    phases.renderWidth = s.size.width;
    phases.displayWidth = s.display.width;
    phases.pOutPhaseCount = &s.phases;
    return !api.query(&s.upscale, &phases.header) && s.phases > 0;
}
} // namespace

bool CreateSwapChain(IDXGIFactory* factory, HWND window, DXGI_SWAP_CHAIN_DESC1& desc,
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen, ID3D12CommandQueue* queue, IDXGISwapChain4** result)
{
    if (FAILED(s.fault) || RequestedGeneration() != Fsr || proxy || desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM || !api.load()) return false;
    ComPtr<ID3D12Device> device;
    if (!queue || FAILED(queue->GetDevice(IID_PPV_ARGS(&device))) || !hardwareAdapter(device.Get())) return false;
    auto copy = desc;
    ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 create{};
    create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12;
    create.swapchain = result;
    create.hwnd = window;
    create.desc = &copy;
    create.fullscreenDesc = fullscreen;
    create.dxgiFactory = factory;
    create.gameQueue = queue;
    if (api.create(&proxy, &create.header, nullptr)) return false;
    proxyQueue = queue;
    swap = *result;
    return true;
}

void UpdateXeSSAvailability(ID3D12Device* device)
{
#ifdef RAYLINK_INTEL
    const bool hardware = device && hardwareAdapter(device);
    xessAvailable = hardware && RayLinkXe::Available(device);
    xessFgAvailable = hardware && RayLinkXe::Generation::Available(device);
#else
    (void)device;
#endif
}

HRESULT CreateXeSSSwapChain(IDXGIFactory2* factory, HWND window, const DXGI_SWAP_CHAIN_DESC1& desc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen, ID3D12CommandQueue* queue, IDXGISwapChain4** result)
{
#ifdef RAYLINK_INTEL
    if (FAILED(s.fault) || RequestedGeneration() != Xess || !queue) return S_FALSE;
    ComPtr<ID3D12Device> device;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device))) || !hardwareAdapter(device.Get())) return S_FALSE;
    return RayLinkXe::Generation::CreateSwapChain(factory, window, desc, fullscreen, queue, result);
#else
    (void)factory; (void)window; (void)desc; (void)fullscreen; (void)queue; (void)result;
    return S_FALSE;
#endif
}

Targets Initialize(Context* device, unsigned width, unsigned height, DXGI_FORMAT format, Log log)
{
    if (FAILED(s.fault) || s.queue) return {};
    if ((!upscaler && !framegen) || !device || !width || !height || !log) return {};
    auto* native = device->Recording().Device();
    auto* queue = device->Recording().Queue();
    if (!native || !queue) return {};
    if (format != DXGI_FORMAT_R8G8B8A8_UNORM)
    {
        log("Unsupported display format. Using native rendering");
        return {};
    }
    const unsigned requested = RequestedGeneration();
    if (requested != framegen) log("Different providers selected. Frame generation disabled");
    s.log = log;
    s.queue = queue;
    s.effects = std::make_unique<Context>(device->Recording());
    if (!ok(s.effects->Initialize(), "Temporal context initialization failed"))
    {
        BeforeResize();
        return {};
    }
    s.size = s.display = {width, height};
    if (upscaler == Xess || requested == Xess)
    {
#ifdef RAYLINK_INTEL
        UpdateXeSSAvailability(native);
        if (upscaler == Xess)
        {
            s.xeUpscale = xessAvailable && RayLinkXe::Initialize(native, quality, width, height, s.size.width, s.size.height);
            if (!s.xeUpscale)
            {
                log("XeSS runtime or device unavailable. Using native rendering");
                if (!RayLinkXe::Release()) { block("XeSS context destruction failed"); return {}; }
            }
            else s.phases = nativeJitterPhases();
        }
        s.xeGenerate = requested == Xess && RayLinkXe::Generation::UsesQueue(queue);
        if (requested == Xess && !s.xeGenerate) log("XeSS frame generation proxy unavailable. Using real frames");
        if (!s.xeUpscale && !s.xeGenerate)
        {
            BeforeResize();
            return {};
        }
#else
        log("XeSS integration unavailable in this build");
        BeforeResize();
        return {};
#endif
    }
    else if (upscaler == Dlss || requested == Dlss)
    {
#ifdef RAYLINK_NVIDIA
        s.nvidia = true;
        s.nvUpscale = upscaler == Dlss;
        s.nvGenerate = requested == Dlss;
        if (!RayLinkNv::InitializeTemporal(width, height, s.size.width, s.size.height, s.nvUpscale, s.nvGenerate) ||
            (!s.nvUpscale && !s.nvGenerate) || !s.size.width || !s.size.height ||
            s.size.width > width || s.size.height > height ||
            (!s.nvUpscale && (s.size.width != width || s.size.height != height)))
        {
            log("NVIDIA temporal effects unavailable. Using native rendering");
            BeforeResize();
            return {};
        }
        s.phases = nativeJitterPhases();
#else
        log("NVIDIA integration unavailable in this build");
        BeforeResize();
        return {};
#endif
    }
    else
    {
        if (!api.load())
        {
            log("AMD runtime unavailable. Using native rendering");
            BeforeResize();
            return {};
        }
        if (!hardwareAdapter(native))
        {
            log("AMD temporal effects need a hardware adapter. Using native rendering");
            BeforeResize();
            return {};
        }
        ffxCreateBackendDX12Desc backend{{FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12, nullptr}, native};
        if (upscaler == Fsr && !createUpscale(backend))
        {
            log("Upscaler initialization failed. Using native resolution");
            if (!api.drop(s.upscale))
            {
                block("AMD failed to release an incomplete upscaler");
                return {};
            }
            s.size = s.display;
        }
        if (requested == Fsr && proxy && proxyQueue == queue)
        {
            ffxCreateContextDescFrameGeneration create{};
            create.header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION, &backend.header};
            create.maxRenderSize = s.size;
            create.displaySize = s.display;
            create.backBufferFormat = ffxApiGetSurfaceFormatDX12(format);
            if (api.create(&s.generate, &create.header, nullptr)) log("Frame generation context unavailable");
        }
        else if (requested == Fsr) log("Frame generation needs a supported proxy on the scene queue");
    }
    if ((!s.nvidia && !s.xeUpscale && !s.xeGenerate && !s.upscale && !s.generate) || !resources(s.effects.get(), native))
    {
        log("Temporal effects disabled. Using native rendering");
        BeforeResize();
        return {};
    }
    if (s.xeUpscale)
    {
        upscaleActive = Xess;
        log("RayLink Intel XeSS active");
    }
    else if (s.nvUpscale) upscaleActive = Dlss;
    else upscaleActive = s.upscale ? Fsr : Off;
    return {s.size.width, s.size.height, s.rtv.Get(), s.dsv.Get()};
}

static float halton(unsigned index, unsigned base)
{
    float value = 0.f, scale = 1.f;
    while (index)
    {
        scale /= float(base);
        value += scale * float(index % base);
        index /= base;
    }
    return value - 0.5f;
}

bool HistoryReset() { return s.reset; }

HRESULT PrepareScene()
{
    return s.fault;
}

void Start(const Camera& camera, float& x, float& y)
{
    if (FAILED(s.fault)) { x = y = 0; return; }
    s.current = camera;
    if (!camera.alternateView)
    {
        s.current.milliseconds += s.skippedMilliseconds;
        s.skippedMilliseconds = 0;
    }
    s.reset = !s.history || CameraCut(s.previous, s.current);
    s.jitter = {};
    if ((s.nvUpscale || s.xeUpscale) && !s.failed && !camera.alternateView)
    {
        if (s.reset) s.sample = 0;
        s.jitter = {halton(s.sample + 1, 2), halton(s.sample + 1, 3)};
        s.sample = (s.sample + 1) % s.phases;
    }
    else if (s.upscale && !s.failed && !camera.alternateView)
    {
        if (s.reset) s.sample = 0;
        ffxQueryDescUpscaleGetJitterOffset jitter{};
        jitter.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTEROFFSET;
        jitter.index = s.sample;
        jitter.phaseCount = s.phases;
        jitter.pOutX = &s.jitter.x;
        jitter.pOutY = &s.jitter.y;
        if (api.query(&s.upscale, &jitter.header))
        {
            s.failed = true;
            s.jitter = {};
            upscaleActive = Off;
            s.log("AMD jitter query failed. Falling back to spatial scaling");
        }
        s.sample = (s.sample + 1) % s.phases;
    }
    if (!camera.alternateView && !s.failed) SkinMotion::Begin(s.skinContext.get(), s.depthView.Get(), s.reset);
    x = s.jitter.x;
    y = s.jitter.y;
}

bool Resolve(RenderTargetView* display, bool temporal)
{
    if (FAILED(s.fault) || !display || !s.effects) return false;
    // The scope view is copied to a texture instead of being presented. Preserve the
    // main camera history, jitter sequence and provider frame ID across that extra draw.
    if (temporal && s.current.alternateView)
    {
        if (s.current.frame == s.previous.frame + 1) s.previous.frame = s.current.frame;
        s.skippedMilliseconds += s.current.milliseconds;
        return spatial(display);
    }
    ++s.frame;
    s.submitted = true;
    if (temporal && !s.failed)
    {
        if (dispatch(display))
        {
            s.previous = s.current;
            s.history = true;
            return true;
        }
        if (FAILED(s.fault)) { SkinMotion::Finish(); return false; }
        s.log("Temporal dispatch failed. Falling back to spatial scaling until resize");
        s.failed = true;
    }
    SkinMotion::Finish();
    if (s.failed) upscaleActive = Off;
    s.history = false;
    return SUCCEEDED(disableGeneration()) && spatial(display);
}

bool ResolveSideView(RenderTargetView* display)
{
    if (FAILED(s.fault) || !display || !s.effects) return false;
    return spatial(display);
}

bool ResolveDepth(DepthStencilView* display, bool sceneRendered)
{
    if (FAILED(s.fault) || !display || !s.effects) return false;
    if (sceneRendered && s.size.width == s.display.width && s.size.height == s.display.height)
    {
        // Both surfaces belong to the D24S8 format family. Preserve stencil too.
        return ok(s.effects->CopyResource(display->Target(), s.depth.Get()), "Temporal depth copy failed");
    }

    // Stencil tags are local to the low-resolution scene. Clear them and leave
    // the far plane as a safe fallback for menus or a failed depth draw.
    s.effects->ClearDepthStencilView(display, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.f, 0);
    if (!sceneRendered) return SUCCEEDED(s.effects->Status());
    auto* ctx = s.effects.get();
    ctx->ClearState();
    D3D11_VIEWPORT viewport{0, 0, float(s.display.width), float(s.display.height), 0, 1};
    ctx->RSSetViewports(1, &viewport);
    ctx->OMSetRenderTargets(0, nullptr, display);
    ctx->OMSetDepthStencilState(s.writeDepth.Get(), 0);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(s.vertex.Get(), nullptr, 0);
    ctx->PSSetShader(s.depthPixel.Get(), nullptr, 0);
    ctx->PSSetShaderResources(0, 1, s.depthView.GetAddressOf());
    ctx->Draw(3, 0);
    ctx->ClearState();
    return ok(ctx->Status(), "Temporal fullscreen draw failed");
}

UINT64 GeneratedFrameDispatches() { return generated.load(); }

HRESULT BeforePresent()
{
    if (FAILED(s.fault)) return s.fault;
    if (!s.submitted)
    {
        s.history = false;
        if (FAILED(disableGeneration())) return s.fault;
    }
#ifdef RAYLINK_NVIDIA
    else if (s.nvidia && s.history) generationActive = RayLinkNv::GenerationActive() ? Dlss : Off;
#endif
    // Menu outputs can skip scene preparation. Consume the drain time once
    // per output, including both waits when detaching the callback.
    proxyWaitUs = micros(s.pendingDrainMs);
    s.pendingDrainMs = 0;
    s.submitted = false;
    return S_OK;
}

HRESULT Suspend()
{
    s.history = false;
    if (FAILED(disableGeneration(true))) return s.fault;
    // Only full teardown can recover a partially released set of contexts.
    return s.fault;
}

HRESULT BeforeSwapPresent(UINT flags)
{
#ifdef RAYLINK_INTEL
    if (FAILED(RayLinkXe::Generation::PresentStart(flags))) return block("XeSS frame presentation setup failed");
#else
    (void)flags;
#endif
    return S_OK;
}

void AfterSwapPresent(HRESULT status, UINT flags)
{
#ifdef RAYLINK_INTEL
    const unsigned count = RayLinkXe::Generation::PresentEnd(status, flags);
    if (s.xeGenerate && !(flags & DXGI_PRESENT_TEST))
    {
        if (count) generated.fetch_add(count);
        generationActive = count ? Xess : Off;
    }
#else
    (void)status; (void)flags;
#endif
}

HRESULT BeforeResize()
{
    // A failed drain or detach is retriable. Do not invalidate any borrowed
    // addresses until the proxy confirms both detachment and completion.
    if (FAILED(disableGeneration(true))) return s.fault;
    if (s.effects && FAILED(s.effects->Recording().Submit(true))) return block("Scene queue drain failed");
    if (s.frames && FAILED(s.frames->WaitIdle())) return block("Temporal queue drain failed");
    if (!api.drop(s.generate) || !api.drop(s.upscale))
        return block("AMD context destruction failed");
#ifdef RAYLINK_NVIDIA
    if (s.nvidia && FAILED(RayLinkNv::ReleaseTemporal())) return block("NVIDIA resource release failed");
#endif
#ifdef RAYLINK_INTEL
    if (!RayLinkXe::Release()) return block("XeSS context destruction failed");
#endif
    SkinMotion::Destroy();
    s = State{};
    temporalGpuUs = temporalWaitUs = proxyWaitUs = 0;
    upscaleActive = Off;
    callbackFailed.store(false);
    return S_OK;
}

HRESULT Shutdown()
{
    if (FAILED(BeforeResize())) return s.fault;
#ifdef RAYLINK_INTEL
    if (FAILED(RayLinkXe::Generation::Shutdown())) return block("XeSS frame generation shutdown failed");
    if (!RayLinkXe::Shutdown()) return block("XeSS runtime shutdown failed");
    xessAvailable = xessFgAvailable = 0;
#endif
    if (!api.drop(proxy)) return block("AMD proxy destruction failed");
    proxyQueue = nullptr;
    swap = nullptr;
    if (api.module) FreeLibrary(api.module);
    api = {};
    return S_OK;
}
} // namespace RayLinkFsr
