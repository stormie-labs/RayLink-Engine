#define NOMINMAX
#include "XeSS.h"
#include "RuntimeLibrary.h"
#include "intel-sdk/inc/xess/xess_d3d12.h"

namespace RayLinkXe
{
namespace
{
struct Api
{
    HMODULE module{};
    decltype(&xessD3D12CreateContext) create{};
    decltype(&xessD3D12Init) init{};
    decltype(&xessGetInputResolution) inputResolution{};
    decltype(&xessSetVelocityScale) velocityScale{};
    decltype(&xessD3D12Execute) execute{};
    decltype(&xessDestroyContext) destroy{};

    bool Load()
    {
        if (module) return true;
        module = RayLinkFsr::LoadAdjacentRuntime(this, L"libxess.dll");
        if (!module) return false;
        create = reinterpret_cast<decltype(create)>(GetProcAddress(module, "xessD3D12CreateContext"));
        init = reinterpret_cast<decltype(init)>(GetProcAddress(module, "xessD3D12Init"));
        inputResolution = reinterpret_cast<decltype(inputResolution)>(GetProcAddress(module, "xessGetInputResolution"));
        velocityScale = reinterpret_cast<decltype(velocityScale)>(GetProcAddress(module, "xessSetVelocityScale"));
        execute = reinterpret_cast<decltype(execute)>(GetProcAddress(module, "xessD3D12Execute"));
        destroy = reinterpret_cast<decltype(destroy)>(GetProcAddress(module, "xessDestroyContext"));
        if (create && init && inputResolution && velocityScale && execute && destroy) return true;
        FreeLibrary(module);
        *this = {};
        return false;
    }
};

Api api;
xess_context_handle_t context{};
constexpr xess_quality_settings_t presets[] = {XESS_QUALITY_SETTING_AA, XESS_QUALITY_SETTING_QUALITY,
    XESS_QUALITY_SETTING_BALANCED, XESS_QUALITY_SETTING_PERFORMANCE, XESS_QUALITY_SETTING_ULTRA_PERFORMANCE};
}

bool Available(ID3D12Device* device)
{
    D3D12_FEATURE_DATA_SHADER_MODEL shaders{D3D_SHADER_MODEL_6_4};
    return device && SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &shaders, sizeof(shaders))) &&
        shaders.HighestShaderModel >= D3D_SHADER_MODEL_6_4 && api.Load();
}

bool Initialize(ID3D12Device* device, unsigned quality, unsigned displayWidth, unsigned displayHeight,
    unsigned& renderWidth, unsigned& renderHeight)
{
    if (context || quality >= ARRAYSIZE(presets) || !displayWidth || !displayHeight || !Available(device) ||
        api.create(device, &context) != XESS_RESULT_SUCCESS)
        return false;
    xess_d3d12_init_params_t init{};
    init.outputResolution = {displayWidth, displayHeight};
    init.qualitySetting = presets[quality];
    init.initFlags = XESS_INIT_FLAG_LDR_INPUT_COLOR;
    xess_2d_t render{};
    if (api.inputResolution(context, &init.outputResolution, init.qualitySetting, &render) != XESS_RESULT_SUCCESS ||
        !render.x || !render.y || render.x > displayWidth || render.y > displayHeight ||
        api.init(context, &init) != XESS_RESULT_SUCCESS ||
        api.velocityScale(context, float(render.x), float(render.y)) != XESS_RESULT_SUCCESS)
        return false;

    renderWidth = render.x;
    renderHeight = render.y;
    return true;
}

bool Dispatch(const RayLinkFsr::NativeFrame& frame)
{
    if (!context) return false;
    xess_d3d12_execute_params_t input{};
    input.pColorTexture = frame.color;
    input.pDepthTexture = frame.depth;
    input.pVelocityTexture = frame.motion;
    input.pOutputTexture = frame.output;
    input.exposureScale = 1.f;
    input.jitterOffsetX = frame.jitterX;
    input.jitterOffsetY = frame.jitterY;
    input.resetHistory = frame.reset;
    input.inputWidth = frame.renderWidth;
    input.inputHeight = frame.renderHeight;
    return api.execute(context, frame.list, &input) == XESS_RESULT_SUCCESS;
}

bool Release()
{
    if (context && api.destroy(context) != XESS_RESULT_SUCCESS) return false;
    context = nullptr;
    return true;
}

bool Shutdown()
{
    if (!Release()) return false;
    if (api.module) FreeLibrary(api.module);
    api = {};
    return true;
}
}
