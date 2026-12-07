#define NOMINMAX
#include "Nvidia.h"
#include "Policy.h"
#include "../../xrCore/raylink_version.h"
#include "../RayLinkFsr/Fsr.h"
#include "../RayLinkFsr/Settings.h"
#include <d3d12.h>
#include <DirectXMath.h>
#include <bcrypt.h>
#include <wrl/client.h>
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <sl.h>
#include <sl_dlss.h>
#include <sl_dlss_g.h>
#include <sl_reflex.h>
#include <sl_pcl.h>
#pragma comment(lib, "bcrypt.lib")

namespace RayLinkNv
{
using namespace RayLinkFsr;
namespace
{
void (*writeLog)(const char*) = nullptr;
void Log(const char* text)
{
    if (writeLog) writeLog(text);
}
constexpr auto ok = sl::Result::eOk;
const sl::ViewportHandle viewport(0);
struct Pin { const wchar_t* name; const char* hash; };
constexpr Pin pins[] = {
#include "RayLinkPins.inl"
};

bool HashMatches(const std::wstring& path, const char* expected)
{
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    BCRYPT_ALG_HANDLE algorithm{};
    BCRYPT_HASH_HANDLE hash{};
    bool valid = BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0 &&
        BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) == 0;
    UCHAR buffer[32768], digest[32]{};
    while (valid)
    {
        DWORD count = 0;
        valid = ReadFile(file, buffer, sizeof(buffer), &count, nullptr) != FALSE;
        if (!count || !valid) break;
        valid = BCryptHashData(hash, buffer, count, 0) == 0;
    }
    valid = valid && BCryptFinishHash(hash, digest, sizeof(digest), 0) == 0;
    if (hash) BCryptDestroyHash(hash);
    if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
    CloseHandle(file);
    constexpr char hex[] = "0123456789abcdef";
    for (unsigned i = 0; valid && i < sizeof(digest); ++i)
        valid = expected[2*i] == hex[digest[i] >> 4] && expected[2*i+1] == hex[digest[i] & 15];
    return valid;
}

bool VerifyRuntime(const std::wstring& folder)
{
    // Streamline discovers plugins. Reject unexpected DLLs as well as altered pins.
    WIN32_FIND_DATAW item{};
    HANDLE files = FindFirstFileW((folder + L"\\*.dll").c_str(), &item);
    if (files == INVALID_HANDLE_VALUE) return false;
    bool allowed = true;
    do
    {
        const auto known = std::find_if(std::begin(pins), std::end(pins),
            [&](const Pin& pin) { return !_wcsicmp(pin.name, item.cFileName); });
        if (known == std::end(pins) || (item.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)))
        {
            allowed = false;
            break;
        }
    } while (FindNextFileW(files, &item));
    allowed = allowed && GetLastError() == ERROR_NO_MORE_FILES;
    FindClose(files);
    if (!allowed) return false;
    for (const Pin& pin : pins)
        if (GetModuleHandleW(pin.name) || !HashMatches(folder + L"\\" + pin.name, pin.hash)) return false;
    return true;
}

struct Runtime
{
    HMODULE module{};
    std::wstring folder;
    const wchar_t* pluginPath{};
    bool initialized{}, presenting{}, simulation{}, rendering{}, evaluated{}, generation{}, measured{}, evaluatedUpscale{};
    sl::FrameToken* token{};
    bool disableFailed{}, sampledLastPresent{};
    unsigned extra{};
    unsigned bufferCount{};
    SL_FUN_DECL(slInit);
    SL_FUN_DECL(slShutdown);
    SL_FUN_DECL(slSetD3DDevice);
    SL_FUN_DECL(slUpgradeInterface);
    SL_FUN_DECL(slIsFeatureSupported);
    SL_FUN_DECL(slGetFeatureFunction);
    SL_FUN_DECL(slSetTagForFrame);
    SL_FUN_DECL(slSetConstants);
    SL_FUN_DECL(slEvaluateFeature);
    SL_FUN_DECL(slFreeResources);
    SL_FUN_DECL(slGetNewFrameToken);
    SL_FUN_DECL(slDLSSGetOptimalSettings);
    SL_FUN_DECL(slDLSSSetOptions);
    SL_FUN_DECL(slDLSSGGetState);
    SL_FUN_DECL(slDLSSGSetOptions);
    SL_FUN_DECL(slReflexGetState);
    SL_FUN_DECL(slReflexSetOptions);
    SL_FUN_DECL(slReflexSleep);
    SL_FUN_DECL(slPCLSetMarker);

    template<class T> bool load(T*& target, const char* name)
    {
        target = reinterpret_cast<T*>(GetProcAddress(module, name));
        return target != nullptr;
    }
    template<class T> bool feature(sl::Feature id, T*& target, const char* name)
    {
        void* address{};
        if (slGetFeatureFunction(id, name, address) != ok || !address) return false;
        target = reinterpret_cast<T*>(address);
        return true;
    }
} sdk;

bool Open(ID3D12Device* device)
{
    wchar_t path[32768];
    const DWORD size = GetModuleFileNameW(nullptr, path, ARRAYSIZE(path));
    if (!size || size >= ARRAYSIZE(path)) return false;
    sdk.folder = std::wstring(path, size);
    sdk.folder.resize(sdk.folder.find_last_of(L'\\') + 1);
    sdk.folder += L"RayLinkNv";
    if (!VerifyRuntime(sdk.folder)) return false;
    sdk.module = LoadLibraryExW((sdk.folder + L"\\sl.interposer.dll").c_str(), nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!sdk.module) return false;
#define CORE(name) sdk.load(sdk.name, #name)
    if (!(CORE(slInit) && CORE(slShutdown) && CORE(slSetD3DDevice) && CORE(slUpgradeInterface) &&
        CORE(slIsFeatureSupported) && CORE(slGetFeatureFunction) && CORE(slSetTagForFrame) &&
        CORE(slSetConstants) && CORE(slEvaluateFeature) && CORE(slFreeResources) && CORE(slGetNewFrameToken)))
        return false;
#undef CORE
    static constexpr sl::Feature features[] = {sl::kFeatureDLSS, sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL};
    sl::Preferences prefs{};
    prefs.flags = sl::PreferenceFlags::eUseManualHooking | sl::PreferenceFlags::eDisableCLStateTracking |
        sl::PreferenceFlags::eUseDXGIFactoryProxy | sl::PreferenceFlags::eUseFrameBasedResourceTagging;
    prefs.engine = sl::EngineType::eCustom;
    prefs.engineVersion = RAYLINK_ENGINE_VERSION;
    prefs.projectId = "a811a2ca-fc79-485c-bb2b-55e15f65ac43";
    prefs.renderAPI = sl::RenderAPI::eD3D12;
    sdk.pluginPath = sdk.folder.c_str();
    prefs.pathsToPlugins = &sdk.pluginPath;
    prefs.numPathsToPlugins = 1;
    prefs.featuresToLoad = features;
    prefs.numFeaturesToLoad = ARRAYSIZE(features);
    if (sdk.slInit(prefs, sl::kSDKVersion) != ok) return false;
    sdk.initialized = true;
    if (sdk.slSetD3DDevice(device) != ok) return false;
    LUID luid = device->GetAdapterLuid();
    sl::AdapterInfo adapter{};
    adapter.deviceLUID = reinterpret_cast<uint8_t*>(&luid);
    adapter.deviceLUIDSizeInBytes = sizeof(luid);
    const auto supported = [&](sl::Feature id) { return sdk.slIsFeatureSupported(id, adapter) == ok; };
#define FEATURE(id, name) sdk.feature(sl::id, sdk.name, #name)
    dlssAvailable = supported(sl::kFeatureDLSS) && FEATURE(kFeatureDLSS, slDLSSGetOptimalSettings) &&
        FEATURE(kFeatureDLSS, slDLSSSetOptions);
    sl::ReflexState latency{};
    reflexAvailable = supported(sl::kFeatureReflex) && FEATURE(kFeatureReflex, slReflexGetState) &&
        FEATURE(kFeatureReflex, slReflexSetOptions) && FEATURE(kFeatureReflex, slReflexSleep) &&
        FEATURE(kFeaturePCL, slPCLSetMarker) && sdk.slReflexGetState(latency) == ok && latency.lowLatencyAvailable;
    sl::DLSSGState generation{};
    const bool fg = supported(sl::kFeatureDLSS_G) && FEATURE(kFeatureDLSS_G, slDLSSGGetState) &&
        FEATURE(kFeatureDLSS_G, slDLSSGSetOptions) && sdk.slDLSSGGetState(viewport, generation, nullptr) == ok;
    dlssFgMax = MaxMultiplier(fg, reflexAvailable != 0, generation.numFramesToGenerateMax);
#undef FEATURE
    return true;
}

void Mark(sl::PCLMarker marker)
{
    if (reflexActive && sdk.token && sdk.slPCLSetMarker(marker, *sdk.token) != ok)
    {
        reflexActive = 0;
        sdk.extra = 0;
        SuspendTemporal();
    }
}

sl::Constants Constants(const NativeFrame& f)
{
    using namespace DirectX;
    const auto matrix = [](const float* data)
    {
        XMFLOAT4X4 value;
        std::memcpy(&value, data, sizeof(value));
        return XMLoadFloat4x4(&value);
    };
    const auto store = [](sl::float4x4& target, FXMMATRIX value)
    {
        XMFLOAT4X4 out;
        XMStoreFloat4x4(&out, value);
        std::memcpy(&target, &out, sizeof(out));
    };
    const Camera& c = *f.current;
    sl::Constants values{};
    const auto projection = matrix(c.projection);
    const auto previous = XMMatrixInverse(nullptr, matrix(c.viewProjection)) * matrix(f.previous->viewProjection);
    store(values.cameraViewToClip, projection);
    store(values.clipToCameraView, XMMatrixInverse(nullptr, projection));
    store(values.clipToLensClip, XMMatrixIdentity());
    store(values.clipToPrevClip, previous);
    store(values.prevClipToClip, XMMatrixInverse(nullptr, previous));
    values.cameraPos = {c.position[0], c.position[1], c.position[2]};
    values.cameraUp = {c.up[0], c.up[1], c.up[2]};
    values.cameraRight = {c.right[0], c.right[1], c.right[2]};
    values.cameraFwd = {c.forward[0], c.forward[1], c.forward[2]};
    values.cameraNear = c.nearPlane;
    values.cameraFar = c.farPlane;
    values.cameraFOV = c.verticalFov;
    values.cameraAspectRatio = float(f.displayWidth) / float(f.displayHeight);
    values.jitterOffset = {f.jitterX, f.jitterY};
    values.cameraPinholeOffset = {0.f, 0.f};
    values.mvecScale = {1.f, 1.f};
    values.cameraMotionIncluded = sl::Boolean::eTrue;
    values.motionVectors3D = values.depthInverted = sl::Boolean::eFalse;
    values.reset = f.reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    return values;
}
}

void SetLog(void (*write)(const char*)) { writeLog = write; }

HRESULT CreateSwapChain(ID3D12Device* device, ID3D12CommandQueue* queue, IDXGIFactory2* factory, HWND window,
    DXGI_SWAP_CHAIN_DESC1& desc, DXGI_SWAP_CHAIN_FULLSCREEN_DESC& fullscreen, IDXGISwapChain1** chain)
{
    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
    Microsoft::WRL::ComPtr<IDXGIFactory4> factory4;
    DXGI_ADAPTER_DESC1 info{};
    if (FAILED(factory->QueryInterface(IID_PPV_ARGS(&factory4))) ||
        FAILED(factory4->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&adapter))) ||
        FAILED(adapter->GetDesc1(&info)) || info.VendorId != 0x10de) return S_FALSE;
    if (!Open(device))
    {
        Log("Streamline runtime missing, untrusted or unavailable. Using ordinary presentation.");
        if (FAILED(Shutdown())) return E_FAIL;
        return S_FALSE;
    }
    char message[128];
    std::snprintf(message, sizeof(message), "Adapter capabilities: DLSS %d, maximum frame multiplier %d, Reflex %d",
        dlssAvailable, dlssFgMax, reflexAvailable);
    Log(message);
    const bool wantsGeneration = RequestedGeneration() == Dlss && dlssFgMax >= 2;
    if (RequestedGeneration() == Fsr || (!(upscaler == Dlss && dlssAvailable) &&
        !wantsGeneration && !(reflex && reflexAvailable))) return S_FALSE;

    // Streamline 2.14.16 retains the original factory when constructing its proxy.
    // The incoming pointer stays borrowed even when an upgrade fails.
    void* upgraded = factory;
    if (sdk.slUpgradeInterface(&upgraded) != ok || !upgraded || upgraded == factory)
    {
        Log("Factory upgrade failed. Using ordinary presentation.");
        if (FAILED(Shutdown())) return E_FAIL;
        return S_FALSE;
    }
    Microsoft::WRL::ComPtr<IDXGIFactory2> proxy;
    proxy.Attach(static_cast<IDXGIFactory2*>(upgraded));
    if (FAILED(proxy->CreateSwapChainForHwnd(queue, window, &desc, &fullscreen, nullptr, chain)))
    {
        Log("Swap chain creation failed. Using ordinary presentation.");
        proxy.Reset();
        if (FAILED(Shutdown())) return E_FAIL;
        return S_FALSE;
    }
    sdk.presenting = true;
    sdk.bufferCount = desc.BufferCount;
    if (reflexAvailable && (reflex || wantsGeneration))
    {
        sl::ReflexOptions options{};
        options.mode = reflex == 2 ? sl::ReflexMode::eLowLatencyWithBoost : sl::ReflexMode::eLowLatency;
        if (sdk.slReflexSetOptions(options) == ok) reflexActive = reflex == 2 ? 2u : 1u;
    }
    return S_OK;
}

bool InitializeTemporal(unsigned width, unsigned height, unsigned& renderWidth, unsigned& renderHeight,
    bool& upscale, bool& generate)
{
    renderWidth = width;
    renderHeight = height;
    upscale = upscale && sdk.presenting && dlssAvailable;
    generate = generate && sdk.presenting && reflexActive && dlssFgMax >= 2;
    if (upscale)
    {
        constexpr sl::DLSSMode modes[] = {sl::DLSSMode::eDLAA, sl::DLSSMode::eMaxQuality,
            sl::DLSSMode::eBalanced, sl::DLSSMode::eMaxPerformance, sl::DLSSMode::eUltraPerformance};
        sl::DLSSOptions options{};
        options.mode = modes[quality < ARRAYSIZE(modes) ? quality : 1];
        options.outputWidth = width;
        options.outputHeight = height;
        options.colorBuffersHDR = sl::Boolean::eFalse;
        options.useAutoExposure = sl::Boolean::eTrue;
        sl::DLSSOptimalSettings size{};
        upscale = sdk.slDLSSGetOptimalSettings(options, size) == ok &&
            size.optimalRenderWidth && size.optimalRenderHeight &&
            size.optimalRenderWidth <= width && size.optimalRenderHeight <= height &&
            sdk.slDLSSSetOptions(viewport, options) == ok;
        if (upscale)
        {
            renderWidth = size.optimalRenderWidth;
            renderHeight = size.optimalRenderHeight;
        }
    }
    sdk.extra = generate ? GeneratedFrames(dlssMultiplier, dlssFgMax) : 0;
    generate = sdk.extra != 0;
    return upscale || generate;
}

bool DispatchTemporal(const NativeFrame& f)
{
    if (!sdk.presenting || !sdk.token || !f.current || !f.previous || !f.list) return false;
    const auto constants = Constants(f);
    if (sdk.slSetConstants(constants, *sdk.token, viewport) != ok) return false;
    const sl::Extent input{0, 0, f.renderWidth, f.renderHeight};
    const sl::Extent display{0, 0, f.displayWidth, f.displayHeight};
    const auto resource = [](ID3D12Resource* image) {
        return sl::Resource(sl::ResourceType::eTex2d, image, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    };
    auto color = resource(f.color), depth = resource(f.depth), motion = resource(f.motion), output = resource(f.output);
    const bool generate = f.generate && sdk.extra && reflexActive && !f.reset;
    const auto life = generate ? sl::ResourceLifecycle::eValidUntilPresent : sl::ResourceLifecycle::eValidUntilEvaluate;
    sl::ResourceTag tags[] = {
        {&depth, sl::kBufferTypeDepth, life, &input},
        {&motion, sl::kBufferTypeMotionVectors, life, &input},
        {&color, sl::kBufferTypeScalingInputColor, sl::ResourceLifecycle::eValidUntilEvaluate, &input},
        {&output, sl::kBufferTypeScalingOutputColor, sl::ResourceLifecycle::eValidUntilEvaluate, &display}
    };
    if (sdk.slSetTagForFrame(*sdk.token, viewport, tags, f.upscale ? 4 : 2, f.list) != ok) return false;
    if (f.upscale)
    {
        const sl::BaseStructure* inputs[] = {&viewport};
        if (sdk.slEvaluateFeature(sl::kFeatureDLSS, *sdk.token, inputs, 1, f.list) != ok) return false;
        sdk.evaluatedUpscale = true;
    }
    if (!generate)
    {
        SuspendTemporal();
        return true;
    }
    // Supply HUD-less color only after SR has written it. UI is composed later
    // into the independent display image.
    sl::ResourceTag hudless(&output, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent, &display);
    if (sdk.slSetTagForFrame(*sdk.token, viewport, &hudless, 1, f.list) != ok)
    {
        SuspendTemporal();
        return true;
    }
    if (!sdk.generation)
    {
        sl::DLSSGOptions options{};
        options.mode = sl::DLSSGMode::eOn;
        options.numFramesToGenerate = sdk.extra;
        options.numBackBuffers = sdk.bufferCount;
        options.mvecDepthWidth = f.renderWidth;
        options.mvecDepthHeight = f.renderHeight;
        options.colorWidth = f.displayWidth;
        options.colorHeight = f.displayHeight;
        options.colorBufferFormat = options.hudLessBufferFormat = f.output->GetDesc().Format;
        options.mvecBufferFormat = f.motion->GetDesc().Format;
        options.depthBufferFormat = f.depth->GetDesc().Format;
        sdk.generation = sdk.slDLSSGSetOptions(viewport, options) == ok;
        if (!sdk.generation)
        {
            Log("Frame generation activation failed. Continuing with real frames.");
            sdk.extra = 0;
        }
    }
    sdk.evaluated = sdk.generation;
    return true;
}

bool GenerationActive() { return sdk.generation && sdk.measured; }

HRESULT SuspendTemporal()
{
    if (sdk.generation || sdk.disableFailed)
    {
        const sl::DLSSGOptions off{};
        if (sdk.slDLSSGSetOptions(viewport, off) != ok)
        {
            Log("Streamline failed to suspend frame generation.");
            sdk.extra = 0;
            sdk.disableFailed = true;
        }
        else sdk.disableFailed = false;
    }
    sdk.generation = sdk.measured = sdk.evaluated = false;
    if (generationActive == Dlss) generationActive = Off;
    return sdk.disableFailed ? E_FAIL : S_OK;
}

HRESULT ReleaseTemporal()
{
    if (FAILED(SuspendTemporal())) return E_FAIL;
    if (sdk.evaluatedUpscale && sdk.slFreeResources(sl::kFeatureDLSS, viewport) != ok) return E_FAIL;
    sdk.evaluatedUpscale = false;
    sdk.extra = 0;
    return S_OK;
}

HRESULT Shutdown()
{
    if (FAILED(ReleaseTemporal())) return E_FAIL;
    if (sdk.initialized && sdk.slShutdown() != ok) return E_FAIL;
    if (sdk.module) FreeLibrary(sdk.module);
    sdk = Runtime{};
    reflexActive = 0;
    dlssAvailable = dlssFgMax = reflexAvailable = 0;
    return S_OK;
}

void SimulationStart()
{
    if (!sdk.presenting) return;
    if (sdk.simulation) Mark(sl::PCLMarker::eSimulationEnd);
    if (sdk.rendering) Mark(sl::PCLMarker::eRenderSubmitEnd);
    sdk.simulation = sdk.rendering = sdk.evaluated = false;
    sdk.token = nullptr;
    if (sdk.slGetNewFrameToken(sdk.token, nullptr) != ok || !sdk.token) return;
    if (reflexActive && sdk.slReflexSleep(*sdk.token) != ok)
    {
        reflexActive = 0;
        sdk.extra = 0;
        SuspendTemporal();
    }
    Mark(sl::PCLMarker::eSimulationStart);
    sdk.simulation = true;
}

void RenderStart()
{
    if (!sdk.presenting || sdk.rendering) return;
    if (!sdk.token) SimulationStart();
    if (sdk.simulation) Mark(sl::PCLMarker::eSimulationEnd);
    sdk.simulation = false;
    Mark(sl::PCLMarker::eRenderSubmitStart);
    sdk.rendering = true;
}

HRESULT PresentStart()
{
    if (!sdk.presenting) return S_OK;
    if (!sdk.evaluated) SuspendTemporal();
    if (sdk.rendering) Mark(sl::PCLMarker::eRenderSubmitEnd);
    sdk.rendering = false;
    Mark(sl::PCLMarker::ePresentStart);
    return sdk.disableFailed ? E_FAIL : S_OK;
}

void PresentEnd()
{
    if (!sdk.presenting) return;
    Mark(sl::PCLMarker::ePresentEnd);
    // The SDK counts all presents since the last query, including ordinary menu frames.
    sl::DLSSGState state{};
    const bool sampled = dlssFgMax >= 2 && sdk.slDLSSGGetState(viewport, state, nullptr) == ok;
    if (sdk.generation)
    {
        if (!sampled || state.status != sl::DLSSGStatus::eOk)
        {
            Log("Frame generation reported an invalid presentation. Disabling it.");
            SuspendTemporal();
            sdk.extra = 0;
        }
        else
        {
            sdk.measured = sdk.sampledLastPresent && state.numFramesActuallyPresented > 1;
            generationActive = sdk.measured ? Dlss : Off;
        }
    }
    sdk.sampledLastPresent = sampled;
    sdk.token = nullptr;
    sdk.evaluated = false;
}
}
