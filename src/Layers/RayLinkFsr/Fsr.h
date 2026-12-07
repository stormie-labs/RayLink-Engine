#pragma once
#include <d3d11.h>
#include <dxgi1_5.h>
struct ID3D12CommandQueue;
struct ID3D12Device;
struct ID3D12GraphicsCommandList;
struct ID3D12Resource;

namespace RayLinkFsr
{
bool CreateSwapChain(IDXGIFactory*, HWND, DXGI_SWAP_CHAIN_DESC1&, DXGI_SWAP_CHAIN_FULLSCREEN_DESC*,
    ID3D12CommandQueue*, IDXGISwapChain4**);
HRESULT Suspend();
HRESULT BeforeResize();
UINT64 GeneratedFrameDispatches();
HRESULT BeforePresent();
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
    ID3D11RenderTargetView* color;
    ID3D11DepthStencilView* depth;
};
using Log = void (*)(const char*);
Targets Initialize(ID3D11Device*, ID3D11DeviceContext*, ID3D12Device*, ID3D12CommandQueue*,
    unsigned width, unsigned height, DXGI_FORMAT, Log);
void Start(const Camera&, float& jitterX, float& jitterY);
bool Resolve(ID3D11RenderTargetView* display, bool temporal);
bool ResolveDepth(ID3D11DepthStencilView* display, bool sceneRendered);
}
