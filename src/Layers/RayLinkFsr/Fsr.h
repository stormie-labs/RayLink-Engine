#pragma once
#include <d3d12.h>
#include <dxgi1_5.h>
namespace dx12::scene { class Context; class RenderTargetView; class DepthStencilView; }

namespace RayLinkFsr
{
bool CreateSwapChain(IDXGIFactory*, HWND, DXGI_SWAP_CHAIN_DESC1&, DXGI_SWAP_CHAIN_FULLSCREEN_DESC*,
    ID3D12CommandQueue*, IDXGISwapChain4**);
HRESULT CreateXeSSSwapChain(IDXGIFactory2*, HWND, const DXGI_SWAP_CHAIN_DESC1&, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*,
    ID3D12CommandQueue*, IDXGISwapChain4**);
HRESULT Suspend();
HRESULT BeforeResize();
UINT64 GeneratedFrameDispatches();
HRESULT BeforePresent();
HRESULT BeforeSwapPresent(UINT flags);
void AfterSwapPresent(HRESULT, UINT flags);
HRESULT Shutdown();

struct Camera
{
    float viewProjection[16], projection[16], view[16], position[3], up[3], right[3], forward[3];
    float nearPlane, farPlane, verticalFov, milliseconds;
    unsigned frame;
    bool alternateView, scopeActive, scopeOverlay;
};
// Borrowed through dispatch. Every texture enters and leaves in NON_PIXEL_SHADER_RESOURCE.
// Motion is in unjittered current-to-previous UV units. Matrices use row vectors.
struct NativeFrame
{
    ID3D12GraphicsCommandList* list;
    ID3D12Resource *color, *depth, *motion, *output;
    const Camera *current, *previous;
    float jitterX, jitterY;
    bool reset, upscale, generate;
    unsigned renderWidth, renderHeight, displayWidth, displayHeight;
};
struct Targets
{
    unsigned width, height;
    dx12::scene::RenderTargetView* color;
    dx12::scene::DepthStencilView* depth;
};
using Log = void (*)(const char*);
void UpdateXeSSAvailability(ID3D12Device*);
Targets Initialize(dx12::scene::Context*,
    unsigned width, unsigned height, DXGI_FORMAT, Log);
// Call before any scene writes, including menus and secondary cameras.
HRESULT PrepareScene();
bool HistoryReset();
void Start(const Camera&, float& jitterX, float& jitterY);
bool Resolve(dx12::scene::RenderTargetView* display, bool temporal);
// A view drawn inside the frame beside the main camera: stretched to the display, the main camera's history untouched.
bool ResolveSideView(dx12::scene::RenderTargetView* display);
bool ResolveDepth(dx12::scene::DepthStencilView* display, bool sceneRendered);
}
