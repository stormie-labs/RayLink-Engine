#pragma once
#include <d3d12.h>
#include <dxgi1_4.h>
#include "Native/Frames.h"

namespace dx12
{
namespace scene { class Context; class Image; }
ID3D12Device* Device();
ID3D12CommandQueue* Queue();
scene::Context* SceneContext();
scene::Image* SceneColor();
DXGI_FORMAT SceneFormat();
HRESULT CheckDisplays();
bool Probe();
HRESULT SelectOutput(IDXGIFactory2*, HMONITOR, IDXGIAdapter1**, IDXGIOutput**);
HRESULT Create(IDXGIAdapter1*, UINT flags, scene::Context**, scene::Context**, D3D_FEATURE_LEVEL*);
HRESULT CreateHeadless(scene::Context**, scene::Context**, D3D_FEATURE_LEVEL*);
HRESULT CreateSwapChain(IDXGIFactory2*, HWND, DXGI_SWAP_CHAIN_DESC1&,
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC&, IDXGISwapChain1**);
HRESULT CreateColor(IDXGISwapChain1*, scene::Image**);
struct OutputTimings
{
    double waitUs{}, submitUs{}, presentUs{}, gpuBatchUs{};
};
OutputTimings GetOutputTimings(); // Recording thread only, including standalone Submit.
struct FarSunTimings { unsigned frames{}, saved{}, reused{}, failures{}; };
struct FrameReport
{
    OutputTimings output;
    native::PassTimings passes;
    FarSunTimings farSun;
    unsigned treeInstances{}, treeDraws{};
    unsigned canopyInstances{}, canopyDraws{};
    int temporalGpuUs{}, temporalWaitUs{}, proxyWaitUs{};
    bool available{};
};
FrameReport RequestFrameReport(); // Safe on console workers.
void SetFarSunTimings(unsigned frames, unsigned saved, unsigned reused, unsigned failures);
void RecordTreeShadowDraw(unsigned instances);
void RecordCanopyDraw(unsigned instances);
void MarkPass(native::Pass, bool begin);
HRESULT Submit(IDXGISwapChain1*);
HRESULT Present(IDXGISwapChain1*, UINT interval, UINT flags);
HRESULT WaitIdle();
HRESULT BeforeResize(bool keepSceneViews = false);
HRESULT Shutdown();
}
