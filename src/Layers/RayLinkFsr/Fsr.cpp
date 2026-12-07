#define NOMINMAX
#include "Fsr.h"
#include "Settings.h"
#include "Temporal.h"
#include "SkinMotion.h"
#ifdef RAYLINK_NVIDIA
#include "../RayLinkNv/Nvidia.h"
#endif
#include <d3d11on12.h>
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
        HMODULE owner{};
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(this), &owner)) return false;
        wchar_t path[32768];
        const auto length = GetModuleFileNameW(owner, path, ARRAYSIZE(path));
        if (!length || length >= ARRAYSIZE(path)) return false;
        std::wstring file(path, length);
        file.resize(file.find_last_of(L"\\/") + 1);
        file += L"amd_fidelityfx_dx12.dll";
        module = LoadLibraryExW(file.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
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
IDXGISwapChain4* swap{}; // borrowed from the renderer, also retained by the proxy context
std::atomic_bool callbackFailed{};
std::atomic<UINT64> generated{};
constexpr auto readState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
struct Texture
{
    ComPtr<ID3D12Resource> native;
    ComPtr<ID3D11Resource> wrapped;
};
struct Slot
{
    ComPtr<ID3D12CommandAllocator> allocator;
    UINT64 completion{};
};
struct State
{
    Log log{};
    HRESULT fault = S_OK;
    bool bound{};
    ffxContext upscale{}, generate{};
    FfxApiDimensions2D size{}, display{};
    FfxApiFloatCoords2D jitter{};
    int phases{}, sample{};
    UINT64 frame{};
    Camera previous{}, current{};
    bool reset{}, history{}, submitted{}, failed{}, generationFailed{};
    bool nvidia{}, nvUpscale{}, nvGenerate{};
    float skippedMilliseconds{};
    ComPtr<ID3D11On12Device> bridge;
    ComPtr<ID3D11DeviceContext> immediate, deferred;
    ComPtr<ID3D11Texture2D> color, depth;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11DepthStencilView> dsv;
    ComPtr<ID3D11ShaderResourceView> colorView, depthView;
    ComPtr<ID3D11UnorderedAccessView> depthOut, motionOut;
    ComPtr<ID3D11Buffer> constants;
    ComPtr<ID3D11ComputeShader> motionShader;
    ComPtr<ID3D11VertexShader> vertex;
    ComPtr<ID3D11PixelShader> pixel, depthPixel;
    ComPtr<ID3D11DepthStencilState> writeDepth;
    ComPtr<ID3D11SamplerState> linear;
    Texture input, z, motion, output;
    ID3D12CommandQueue* queue{};
    Slot slots[3];
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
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

bool texture(ID3D12Device* device, Texture& t, FfxApiDimensions2D size, DXGI_FORMAT format, bool uav)
{
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = size.width;
    d.Height = size.height;
    d.MipLevels = d.DepthOrArraySize = 1;
    d.Format = format;
    d.SampleDesc.Count = 1;
    if (uav) d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    CHECK_DX(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, readState, nullptr,
        IID_PPV_ARGS(&t.native)));
    D3D11_RESOURCE_FLAGS flags{};
    flags.BindFlags = D3D11_BIND_SHADER_RESOURCE | (uav ? D3D11_BIND_UNORDERED_ACCESS : 0);
    CHECK_DX(s.bridge->CreateWrappedResource(t.native.Get(), &flags, readState, readState, IID_PPV_ARGS(&t.wrapped)));
    return true;
}

struct Constants
{
    XMFLOAT4X4 currentToPrevious;
    float width, height, jitterX, jitterY;
    unsigned hasSkin, padding[3];
};

bool makeShaders(ID3D11Device* device)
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
    ComPtr<ID3DBlob> cs, vs, ps;
    CHECK_DX(compile("motion", "cs_5_0", &cs));
    CHECK_DX(compile("fullscreenVertex", "vs_5_0", &vs));
    CHECK_DX(compile("scale", "ps_5_0", &ps));
    CHECK_DX(device->CreateComputeShader(cs->GetBufferPointer(), cs->GetBufferSize(), nullptr, &s.motionShader));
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
    D3D11_BUFFER_DESC b{};
    b.ByteWidth = sizeof(Constants);
    b.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    CHECK_DX(device->CreateBuffer(&b, nullptr, &s.constants));
    return true;
}

bool resources(ID3D11Device* device, ID3D12Device* native)
{
    CHECK_DX(device->QueryInterface(IID_PPV_ARGS(&s.bridge)));
    CHECK_DX(device->CreateDeferredContext(0, &s.deferred));
    D3D11_TEXTURE2D_DESC d{};
    d.Width = s.size.width;
    d.Height = s.size.height;
    d.ArraySize = d.MipLevels = d.SampleDesc.Count = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    CHECK_DX(device->CreateTexture2D(&d, nullptr, &s.color));
    CHECK_DX(device->CreateRenderTargetView(s.color.Get(), nullptr, &s.rtv));
    CHECK_DX(device->CreateShaderResourceView(s.color.Get(), nullptr, &s.colorView));
    d.Format = DXGI_FORMAT_R24G8_TYPELESS;
    d.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
    CHECK_DX(device->CreateTexture2D(&d, nullptr, &s.depth));
    D3D11_DEPTH_STENCIL_VIEW_DESC depth{};
    depth.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    depth.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    CHECK_DX(device->CreateDepthStencilView(s.depth.Get(), &depth, &s.dsv));
    D3D11_SHADER_RESOURCE_VIEW_DESC view{};
    view.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    view.Texture2D.MipLevels = 1;
    CHECK_DX(device->CreateShaderResourceView(s.depth.Get(), &view, &s.depthView));
    if (!texture(native, s.input, s.size, DXGI_FORMAT_R8G8B8A8_UNORM, false) ||
        !texture(native, s.z, s.size, DXGI_FORMAT_R32_FLOAT, true) ||
        !texture(native, s.motion, s.size, DXGI_FORMAT_R16G16_FLOAT, true) ||
        !texture(native, s.output, s.display, DXGI_FORMAT_R8G8B8A8_UNORM, true)) return false;
    CHECK_DX(device->CreateUnorderedAccessView(s.z.wrapped.Get(), nullptr, &s.depthOut));
    CHECK_DX(device->CreateUnorderedAccessView(s.motion.wrapped.Get(), nullptr, &s.motionOut));
    for (auto& slot : s.slots)
    {
        CHECK_DX(native->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&slot.allocator)));
    }
    CHECK_DX(native->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s.slots[0].allocator.Get(),
        nullptr, IID_PPV_ARGS(&s.list)));
    CHECK_DX(s.list->Close());
    CHECK_DX(native->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&s.fence)));
    ID3D11Resource* all[] = {s.input.wrapped.Get(), s.z.wrapped.Get(), s.motion.wrapped.Get(), s.output.wrapped.Get()};
    s.bridge->ReleaseWrappedResources(all, ARRAYSIZE(all));
    s.immediate->Flush();
    return makeShaders(device);
}

bool execute()
{
    ComPtr<ID3D11CommandList> commands;
    CHECK_DX(s.deferred->FinishCommandList(FALSE, &commands));
    // Restore the immediate context. Its cache must remain valid for subsequent HUD draws.
    s.immediate->ExecuteCommandList(commands.Get(), TRUE);
    return true;
}

bool spatial(ID3D11RenderTargetView* target)
{
    auto* ctx = s.deferred.Get();
    D3D11_VIEWPORT viewport{0, 0, float(s.display.width), float(s.display.height), 0, 1};
    ctx->RSSetViewports(1, &viewport);
    ctx->OMSetRenderTargets(1, &target, nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(s.vertex.Get(), nullptr, 0);
    ctx->PSSetShader(s.pixel.Get(), nullptr, 0);
    ctx->PSSetShaderResources(1, 1, s.colorView.GetAddressOf());
    ctx->PSSetSamplers(0, 1, s.linear.GetAddressOf());
    ctx->Draw(3, 0);
    return execute();
}

bool inputs()
{
    auto* skin = SkinMotion::Finish();
    XMFLOAT4X4 now, old;
    memcpy(&now, s.current.viewProjection, sizeof(now));
    memcpy(&old, s.previous.viewProjection, sizeof(old));
    Constants data{};
    XMStoreFloat4x4(&data.currentToPrevious, s.reset ? XMMatrixIdentity() :
        XMMatrixInverse(nullptr, XMLoadFloat4x4(&now)) * XMLoadFloat4x4(&old));
    data.width = float(s.size.width);
    data.height = float(s.size.height);
    data.jitterX = s.jitter.x;
    data.jitterY = s.jitter.y;
    data.hasSkin = skin != nullptr;
    ID3D11Resource* shared[] = {s.input.wrapped.Get(), s.z.wrapped.Get(), s.motion.wrapped.Get(), s.output.wrapped.Get()};
    s.bridge->AcquireWrappedResources(shared, ARRAYSIZE(shared));
    auto* ctx = s.deferred.Get();
    ctx->CopyResource(s.input.wrapped.Get(), s.color.Get());
    if (!s.upscale && !s.nvUpscale) ctx->CopyResource(s.output.wrapped.Get(), s.color.Get());
    ctx->UpdateSubresource(s.constants.Get(), 0, nullptr, &data, 0, 0);
    ctx->CSSetConstantBuffers(0, 1, s.constants.GetAddressOf());
    ctx->CSSetShader(s.motionShader.Get(), nullptr, 0);
    ctx->CSSetShaderResources(0, 1, s.depthView.GetAddressOf());
    ctx->CSSetShaderResources(2, 1, &skin);
    ID3D11UnorderedAccessView* out[] = {s.depthOut.Get(), s.motionOut.Get()};
    ctx->CSSetUnorderedAccessViews(0, 2, out, nullptr);
    ctx->Dispatch((s.size.width + 7) / 8, (s.size.height + 7) / 8, 1);
    const bool result = execute();
    s.bridge->ReleaseWrappedResources(shared, ARRAYSIZE(shared));
    s.immediate->Flush();
    return result;
}


void transition(D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {s.output.native.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
    s.list->ResourceBarrier(1, &b);
}

template<class T>
void common(T& desc)
{
    desc.commandList = s.list.Get();
    desc.renderSize = s.size;
    desc.jitterOffset = s.jitter;
    desc.motionVectorScale = {float(s.size.width), float(s.size.height)};
    desc.depth = ffxApiGetResourceDX12(s.z.native.Get());
    desc.motionVectors = ffxApiGetResourceDX12(s.motion.native.Get());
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
    d.color = ffxApiGetResourceDX12(s.input.native.Get());
    d.output = ffxApiGetResourceDX12(s.output.native.Get(), FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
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

bool waitForPresents()
{
    if (!proxy) return true;
    ffxDispatchDescFrameGenerationSwapChainWaitForPresentsDX12 wait{};
    wait.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WAIT_FOR_PRESENTS_DX12;
    if (api.dispatch(&proxy, &wait.header) == FFX_API_RETURN_OK) return true;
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
    cfg.frameGenerationEnabled = enabled;
    if (enabled)
    {
        // Even a failed enable can have handed pointers to the proxy.
        s.bound = true;
        cfg.generationRect = {0, 0, int(s.display.width), int(s.display.height)};
        cfg.frameGenerationCallback = generate;
        cfg.frameGenerationCallbackUserContext = &s.generate;
        cfg.HUDLessColor = ffxApiGetResourceDX12(s.output.native.Get());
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

bool recordEffects()
{
#ifdef RAYLINK_NVIDIA
    if (s.nvidia)
    {
        const NativeFrame frame{s.list.Get(), s.input.native.Get(), s.z.native.Get(), s.motion.native.Get(),
            s.output.native.Get(), &s.current, s.reset ? &s.current : &s.previous, s.jitter.x, s.jitter.y,
            s.reset, s.nvUpscale, s.nvGenerate, s.size.width, s.size.height, s.display.width, s.display.height};
        if (!RayLinkNv::DispatchTemporal(frame)) return false;
        generationActive = RayLinkNv::GenerationActive() ? Dlss : Off;
        return true;
    }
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

bool dispatch(ID3D11RenderTargetView* display)
{
    // The synchronous FG path borrows one HUD-less texture until presentation completes.
    if (s.generate && !waitForPresents()) return false;
    if (!inputs()) return false;
    auto& slot = s.slots[s.frame % ARRAYSIZE(s.slots)];
    const UINT64 complete = s.fence->GetCompletedValue();
    if (complete == UINT64_MAX) return false;
    if (complete < slot.completion)
    {
        CHECK_DX(s.fence->SetEventOnCompletion(slot.completion, nullptr));
    }
    CHECK_DX(slot.allocator->Reset());
    CHECK_DX(s.list->Reset(slot.allocator.Get(), nullptr));
    if (!recordEffects()) return false;
    CHECK_DX(s.list->Close());
    ID3D12CommandList* lists[] = {s.list.Get()};
    s.queue->ExecuteCommandLists(1, lists);
    CHECK_DX(s.queue->Signal(s.fence.Get(), s.frame));
    slot.completion = s.frame;
    ComPtr<ID3D11Resource> destination;
    display->GetResource(&destination);
    auto* output = s.output.wrapped.Get();
    s.bridge->AcquireWrappedResources(&output, 1);
    s.immediate->CopyResource(destination.Get(), output);
    s.bridge->ReleaseWrappedResources(&output, 1);
    s.immediate->Flush();
    return true;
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
    swap = *result;
    return true;
}

Targets Initialize(ID3D11Device* device, ID3D11DeviceContext* context, ID3D12Device* native,
    ID3D12CommandQueue* queue, unsigned width, unsigned height, DXGI_FORMAT format, Log log)
{
    if (FAILED(s.fault) || s.queue) return {};
    if ((!upscaler && !framegen) || !device || !native || !queue || !width || !height) return {};
    if (format != DXGI_FORMAT_R8G8B8A8_UNORM)
    {
        log("Unsupported display format. Using native rendering");
        return {};
    }
    const unsigned requested = RequestedGeneration();
    if (requested != framegen) log("Different providers selected. Frame generation disabled");
    s.log = log;
    s.queue = queue;
    s.immediate = context;
    s.size = s.display = {width, height};
    if (upscaler == Dlss || requested == Dlss)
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
        const float ratio = float(width) / float(s.size.width);
        s.phases = int(std::ceil(8.f * ratio * ratio));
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
        if (requested == Fsr && proxy)
        {
            ffxCreateContextDescFrameGeneration create{};
            create.header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION, &backend.header};
            create.maxRenderSize = s.size;
            create.displaySize = s.display;
            create.backBufferFormat = ffxApiGetSurfaceFormatDX12(format);
            if (api.create(&s.generate, &create.header, nullptr)) log("Frame generation context unavailable");
        }
        else if (requested == Fsr) log("Frame generation needs a supported proxy swap chain at startup");
    }
    if ((!s.nvidia && !s.upscale && !s.generate) || !resources(device, native))
    {
        log("Temporal effects disabled. Using native rendering");
        BeforeResize();
        return {};
    }
    if (!SkinMotion::Create(device, s.size.width, s.size.height, log))
        log("Character motion unavailable. Using camera motion");
    upscaleActive = s.nvUpscale ? Dlss : (s.upscale ? Fsr : Off);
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
    if (s.nvUpscale && !s.failed && !camera.alternateView)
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
    if (!camera.alternateView && !s.failed) SkinMotion::Begin(s.deferred.Get(), s.depthView.Get(), s.reset);
    x = s.jitter.x;
    y = s.jitter.y;
}

bool Resolve(ID3D11RenderTargetView* display, bool temporal)
{
    if (FAILED(s.fault)) return false;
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

bool ResolveDepth(ID3D11DepthStencilView* display, bool sceneRendered)
{
    if (FAILED(s.fault) || !display || !s.immediate) return false;
    if (sceneRendered && s.size.width == s.display.width && s.size.height == s.display.height)
    {
        // Both surfaces belong to the D24S8 format family. Preserve stencil too.
        ComPtr<ID3D11Resource> destination;
        display->GetResource(&destination);
        s.immediate->CopyResource(destination.Get(), s.depth.Get());
        return true;
    }

    // Stencil tags are local to the low-resolution scene. Clear them and leave
    // the far plane as a safe fallback for menus or a failed depth draw.
    s.immediate->ClearDepthStencilView(display, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.f, 0);
    if (!sceneRendered) return true;
    auto* ctx = s.deferred.Get();
    D3D11_VIEWPORT viewport{0, 0, float(s.display.width), float(s.display.height), 0, 1};
    ctx->RSSetViewports(1, &viewport);
    ctx->OMSetRenderTargets(0, nullptr, display);
    ctx->OMSetDepthStencilState(s.writeDepth.Get(), 0);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(s.vertex.Get(), nullptr, 0);
    ctx->PSSetShader(s.depthPixel.Get(), nullptr, 0);
    ctx->PSSetShaderResources(0, 1, s.depthView.GetAddressOf());
    ctx->Draw(3, 0);
    return execute();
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

HRESULT BeforeResize()
{
    // A failed drain or detach is retriable. Do not invalidate any borrowed
    // addresses until the proxy confirms both detachment and completion.
    if (FAILED(disableGeneration(true))) return s.fault;
    if (!api.drop(s.generate) || !api.drop(s.upscale))
        return block("AMD context destruction failed");
#ifdef RAYLINK_NVIDIA
    if (s.nvidia && FAILED(RayLinkNv::ReleaseTemporal())) return block("NVIDIA resource release failed");
#endif
    SkinMotion::Destroy();
    s = State{};
    upscaleActive = Off;
    callbackFailed.store(false);
    return S_OK;
}

HRESULT Shutdown()
{
    if (FAILED(BeforeResize())) return s.fault;
    if (!api.drop(proxy)) return block("AMD proxy destruction failed");
    swap = nullptr;
    if (api.module) FreeLibrary(api.module);
    api = {};
    return S_OK;
}
} // namespace RayLinkFsr
