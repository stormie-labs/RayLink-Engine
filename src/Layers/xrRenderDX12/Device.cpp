#include "Device.h"
#include "ConstantBindings.h"
#include <d3d11_1.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <d3d11on12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <array>
#ifndef RAYLINK_DX12_STANDALONE
#include "../RayLinkFsr/Fsr.h"
#ifdef RAYLINK_NVIDIA
#include "../RayLinkNv/Nvidia.h"
#endif
#endif

namespace dx12
{
using Microsoft::WRL::ComPtr;

namespace
{
#define DX_TRY(call) do { const HRESULT result = (call); if (FAILED(result)) return result; } while (false)

struct Frame
{
    ComPtr<ID3D12CommandAllocator> allocator;
    UINT64 complete = 0;
};

struct ConstantPage
{
    static constexpr UINT capacity = 8u * 1024u * 1024u;
    ComPtr<ID3D12Resource> native;
    ComPtr<ID3D11Buffer> wrapped;
    unsigned char* cpu = nullptr;
    UINT used = 0;
    UINT64 complete = 0;

    HRESULT create(ID3D12Device* device, ID3D11On12Device* bridge)
    {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = capacity;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        constexpr auto state = D3D12_RESOURCE_STATE_GENERIC_READ;
        DX_TRY(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state,
            nullptr, IID_PPV_ARGS(&native)));
        D3D12_RANGE noReads{};
        void* address = nullptr;
        DX_TRY(native->Map(0, &noReads, &address));
        cpu = static_cast<unsigned char*>(address);
        D3D11_RESOURCE_FLAGS flags{};
        flags.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        return bridge->CreateWrappedResource(native.Get(), &flags, state, state, IID_PPV_ARGS(&wrapped));
    }
};

// Monotonic across device recreation. Zero denotes the ordinary D3D11 path.
UINT64 generation = 1;

struct Graphics
{
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    UINT64 serial = 0;
    std::array<ConstantPage, 3> constants{};
    bool offsets = false;
    ComPtr<ID3D11On12Device> bridge;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D12Resource> color;
    ComPtr<ID3D11Texture2D> wrapped;
    ComPtr<ID3D12GraphicsCommandList> list;
    std::array<Frame, DXGI_MAX_SWAP_CHAIN_BUFFERS> frames{};
    bool acquired = false;
} gpu;

HRESULT Wait(UINT64 value)
{
    const UINT64 done = gpu.fence->GetCompletedValue();
    if (done == UINT64_MAX) return gpu.device->GetDeviceRemovedReason();
    if (done < value)
    {
        // A null event makes this a synchronous wait without a per-frame OS handle.
        DX_TRY(gpu.fence->SetEventOnCompletion(value, nullptr));
        return gpu.device->GetDeviceRemovedReason();
    }
    return S_OK;
}

void ReleaseColor()
{
    if (gpu.acquired)
    {
        ID3D11Resource* input = gpu.wrapped.Get();
        gpu.bridge->ReleaseWrappedResources(&input, 1);
        gpu.acquired = false;
    }
}

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* image, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {image, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
    return barrier;
}
}

ID3D12Device* Device() { return gpu.device.Get(); }
ID3D12CommandQueue* Queue() { return gpu.queue.Get(); }

UINT64 ConstantGeneration() { return gpu.offsets ? generation : 0; }

HRESULT UploadConstant(ConstantRange& range, const void* shadow, UINT bytes)
{
    auto& page = gpu.constants[generation % gpu.constants.size()];
    if (!page.used)
    {
        if (!page.wrapped)
        {
            const HRESULT status = page.create(Device(), gpu.bridge.Get());
            if (FAILED(status))
            {
                page = ConstantPage{};
                DX_TRY(Device()->GetDeviceRemovedReason());
                gpu.offsets = false;
                OutputDebugStringA("DX12 constant page unavailable. Using dynamic buffers.\n");
                return S_FALSE;
            }
        }
        else
        {
            // Submit's allocator wait happens too late to protect these CPU writes.
            DX_TRY(Wait(page.complete));
            ID3D11Resource* resource = page.wrapped.Get();
            gpu.bridge->AcquireWrappedResources(&resource, 1);
        }
    }
    if (!range.append(generation, page.cpu, page.capacity, page.used, shadow, bytes))
        return S_FALSE;
    range.buffer = page.wrapped.Get();
    return S_OK;
}

// Preserve unrelated bindings, including direct effect buffers. The renderer
// restores its own ranges on every draw even when the logical table is unchanged.
template<class Get, class Set>
static void UnbindPage(ID3D11Buffer* page, Get get, Set set)
{
    ID3D11Buffer* slots[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT]{};
    auto* context = gpu.context.Get();
    (context->*get)(0, ARRAYSIZE(slots), slots);
    ID3D11Buffer* empty = nullptr;
    for (UINT i = 0; i < ARRAYSIZE(slots); ++i)
    {
        if (slots[i] == page) (context->*set)(i, 1, &empty);
        if (slots[i]) slots[i]->Release();
    }
}

static void ReleaseConstants()
{
    auto& page = gpu.constants[generation % gpu.constants.size()];
    if (!page.used) return;
    UnbindPage(page.wrapped.Get(), &ID3D11DeviceContext::VSGetConstantBuffers, &ID3D11DeviceContext::VSSetConstantBuffers);
    UnbindPage(page.wrapped.Get(), &ID3D11DeviceContext::PSGetConstantBuffers, &ID3D11DeviceContext::PSSetConstantBuffers);
    UnbindPage(page.wrapped.Get(), &ID3D11DeviceContext::GSGetConstantBuffers, &ID3D11DeviceContext::GSSetConstantBuffers);
    UnbindPage(page.wrapped.Get(), &ID3D11DeviceContext::HSGetConstantBuffers, &ID3D11DeviceContext::HSSetConstantBuffers);
    UnbindPage(page.wrapped.Get(), &ID3D11DeviceContext::DSGetConstantBuffers, &ID3D11DeviceContext::DSSetConstantBuffers);
    UnbindPage(page.wrapped.Get(), &ID3D11DeviceContext::CSGetConstantBuffers, &ID3D11DeviceContext::CSSetConstantBuffers);
    ID3D11Resource* resource = page.wrapped.Get();
    gpu.bridge->ReleaseWrappedResources(&resource, 1);
}

static void RetireConstants(UINT64 complete)
{
    auto& page = gpu.constants[generation % gpu.constants.size()];
    if (page.used)
    {
        page.complete = complete;
        page.used = 0;
    }
    ++generation;
}

static HRESULT Open(Graphics& target, IDXGIAdapter1* adapter, UINT flags, ID3D11Device** device,
    ID3D11DeviceContext** context, D3D_FEATURE_LEVEL* level)
{
    if (flags & D3D11_CREATE_DEVICE_DEBUG)
    {
        ComPtr<ID3D12Debug> debug;
        DX_TRY(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)));
        debug->EnableDebugLayer();
    }
    Graphics next;
    constexpr D3D_FEATURE_LEVEL required = D3D_FEATURE_LEVEL_11_0;
    DX_TRY(D3D12CreateDevice(adapter, required, IID_PPV_ARGS(&next.device)));
    D3D12_COMMAND_QUEUE_DESC desc{};
    desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    DX_TRY(next.device->CreateCommandQueue(&desc, IID_PPV_ARGS(&next.queue)));
    DX_TRY(next.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&next.fence)));
    IUnknown* queues[] = {next.queue.Get()};
    ComPtr<ID3D11Device> scene;
    DX_TRY(D3D11On12CreateDevice(next.device.Get(), flags, &required, 1, queues, 1, 0,
        &scene, &next.context, level));
    DX_TRY(scene.As(&next.bridge));
    ComPtr<ID3D11Device1> device1;
    ComPtr<ID3D11DeviceContext1> context1;
    DX_TRY(scene.As(&device1));
    DX_TRY(next.context.As(&context1));
    D3D11_FEATURE_DATA_D3D11_OPTIONS options{};
    next.offsets = SUCCEEDED(scene->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS,
        &options, sizeof(options))) && options.ConstantBufferOffsetting;
    target = std::move(next);
    *device = scene.Detach();
    return target.context.CopyTo(context);
}

HRESULT Create(IDXGIAdapter1* adapter, UINT flags, ID3D11Device** device,
    ID3D11DeviceContext** context, D3D_FEATURE_LEVEL* level)
{
    if (Device()) return DXGI_ERROR_INVALID_CALL;
    return Open(gpu, adapter, flags, device, context, level);
}

// S_FALSE continues enumeration. Any other visitor result stops it.
template<class Visitor>
static HRESULT VisitDisplays(IDXGIFactory2* factory, Visitor visit)
{
    for (UINT i = 0; ; ++i)
    {
        ComPtr<IDXGIAdapter1> adapter;
        const HRESULT next = factory->EnumAdapters1(i, &adapter);
        if (next == DXGI_ERROR_NOT_FOUND) return S_FALSE;
        DX_TRY(next);
        DXGI_ADAPTER_DESC1 desc{};
        DX_TRY(adapter->GetDesc1(&desc));
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
        bool first = true;
        for (UINT j = 0; ; ++j)
        {
            ComPtr<IDXGIOutput> output;
            const HRESULT status = adapter->EnumOutputs(j, &output);
            if (status == DXGI_ERROR_NOT_FOUND) break;
            DX_TRY(status);
            DXGI_OUTPUT_DESC screen{};
            DX_TRY(output->GetDesc(&screen));
            if (!screen.AttachedToDesktop || !screen.Monitor) continue;
            const HRESULT action = visit(adapter.Get(), output.Get(), screen.Monitor, first);
            if (action != S_FALSE) return action;
            first = false;
        }
    }
}

HRESULT SelectOutput(IDXGIFactory2* factory, HMONITOR target, IDXGIAdapter1** adapter, IDXGIOutput** output)
{
    const HRESULT result = VisitDisplays(factory, [&](IDXGIAdapter1* gpuAdapter, IDXGIOutput* display,
        HMONITOR monitor, bool) -> HRESULT
    {
        if (monitor != target) return S_FALSE;
        gpuAdapter->AddRef();
        display->AddRef();
        *adapter = gpuAdapter;
        *output = display;
        return S_OK;
    });
    return result == S_FALSE ? DXGI_ERROR_NOT_FOUND : result;
}

bool Probe()
{
    // The launcher has no profile monitor. Every selectable adapter must work.
    ComPtr<IDXGIFactory2> factory;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)))) return false;
    bool found = false;
    const HRESULT result = VisitDisplays(factory.Get(), [&](IDXGIAdapter1* adapter, IDXGIOutput*,
        HMONITOR, bool first) -> HRESULT
    {
        if (!first) return S_FALSE;
        Graphics probe;
        ComPtr<ID3D11Device> scene;
        ComPtr<ID3D11DeviceContext> context;
        D3D_FEATURE_LEVEL level{};
        DX_TRY(Open(probe, adapter, D3D11_CREATE_DEVICE_BGRA_SUPPORT, &scene, &context, &level));
        found = true;
        return S_FALSE;
    });
    return SUCCEEDED(result) && found;
}

HRESULT CreateSwapChain(IDXGIFactory2* factory, HWND window, DXGI_SWAP_CHAIN_DESC1& desc,
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC& fullscreen, IDXGISwapChain1** chain)
{
#ifndef RAYLINK_DX12_STANDALONE
#ifdef RAYLINK_NVIDIA
    const HRESULT nv = RayLinkNv::CreateSwapChain(Device(), Queue(), factory, window, desc, fullscreen, chain);
    if (nv != S_FALSE) return nv;
#endif
    ComPtr<IDXGISwapChain4> proxy;
    if (RayLinkFsr::CreateSwapChain(factory, window, desc, &fullscreen, Queue(), &proxy))
        return proxy ? proxy.CopyTo(chain) : E_UNEXPECTED;
#endif
    return factory->CreateSwapChainForHwnd(Queue(), window, &desc, &fullscreen, nullptr, chain);
}

HRESULT CreateColor(IDXGISwapChain1* chain, ID3D11Texture2D** texture)
{
    if (gpu.wrapped) return DXGI_ERROR_INVALID_CALL;
    DXGI_SWAP_CHAIN_DESC1 swap{};
    DX_TRY(chain->GetDesc1(&swap));
    D3D12_RESOURCE_DESC image{};
    image.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    image.Width = swap.Width;
    image.Height = swap.Height;
    image.DepthOrArraySize = image.MipLevels = 1;
    image.Format = swap.Format;
    image.SampleDesc.Count = 1;
    image.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    DX_TRY(Device()->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &image,
        D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&gpu.color)));
    D3D11_RESOURCE_FLAGS flags{};
    flags.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    DX_TRY(gpu.bridge->CreateWrappedResource(gpu.color.Get(), &flags, D3D12_RESOURCE_STATE_RENDER_TARGET,
        D3D12_RESOURCE_STATE_COPY_SOURCE, IID_PPV_ARGS(&gpu.wrapped)));
    // CreateWrappedResource hands the first frame to D3D11 already acquired.
    gpu.acquired = true;
    return gpu.wrapped.CopyTo(texture);
}

HRESULT Submit(IDXGISwapChain1* chain)
{
    if (!gpu.acquired) return DXGI_ERROR_INVALID_CALL;
    ComPtr<IDXGISwapChain3> swap;
    DX_TRY(chain->QueryInterface(IID_PPV_ARGS(&swap)));
    const UINT index = swap->GetCurrentBackBufferIndex();
    if (index >= gpu.frames.size()) return E_UNEXPECTED;
    Frame& frame = gpu.frames[index];
    ComPtr<ID3D12Resource> output;
    DX_TRY(swap->GetBuffer(index, IID_PPV_ARGS(&output)));
    DX_TRY(Wait(frame.complete));
    if (!frame.allocator)
        DX_TRY(Device()->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&frame.allocator)));
    DX_TRY(frame.allocator->Reset());
    if (!gpu.list)
        DX_TRY(Device()->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, frame.allocator.Get(),
            nullptr, IID_PPV_ARGS(&gpu.list)));
    else
        DX_TRY(gpu.list->Reset(frame.allocator.Get(), nullptr));

    ReleaseColor();
    ReleaseConstants();
    gpu.context->Flush();
    const auto begin = Transition(output.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
    gpu.list->ResourceBarrier(1, &begin);
    gpu.list->CopyResource(output.Get(), gpu.color.Get());
    const D3D12_RESOURCE_BARRIER end[] = {
        Transition(output.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT),
        Transition(gpu.color.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET)
    };
    gpu.list->ResourceBarrier(2, end);
    DX_TRY(gpu.list->Close());
    ID3D12CommandList* commands[] = {gpu.list.Get()};
    Queue()->ExecuteCommandLists(1, commands);
    frame.complete = ++gpu.serial;
    DX_TRY(Queue()->Signal(gpu.fence.Get(), frame.complete));

    RetireConstants(frame.complete);

    // Further scene work is ordered after these barriers on the very same queue.
    ID3D11Resource* input = gpu.wrapped.Get();
    gpu.bridge->AcquireWrappedResources(&input, 1);
    gpu.acquired = true;
    return S_OK;
}

HRESULT Present(IDXGISwapChain1* chain, UINT interval, UINT flags)
{
#ifndef RAYLINK_DX12_STANDALONE
    DX_TRY(RayLinkFsr::BeforePresent());
#endif
    DX_TRY(Submit(chain));
#ifdef RAYLINK_NVIDIA
    DX_TRY(RayLinkNv::PresentStart());
#endif
    const HRESULT status = chain->Present(interval, flags);
#ifdef RAYLINK_NVIDIA
    RayLinkNv::PresentEnd();
#endif
    return status;
}

HRESULT WaitIdle()
{
    if (!Queue()) return S_OK;
    ReleaseConstants();
    gpu.context->Flush();
    DX_TRY(Queue()->Signal(gpu.fence.Get(), ++gpu.serial));
    RetireConstants(gpu.serial);
    return Wait(gpu.serial);
}

HRESULT BeforeResize(bool keepSceneViews)
{
    if (!Device()) return S_OK;
    if (!keepSceneViews)
    {
        gpu.context->OMSetRenderTargets(0, nullptr, nullptr);
        ReleaseColor();
    }
    DX_TRY(WaitIdle());
#ifndef RAYLINK_DX12_STANDALONE
    DX_TRY(keepSceneViews ? RayLinkFsr::Suspend() : RayLinkFsr::BeforeResize());
#endif
    gpu.list.Reset();
    gpu.frames = {};
    if (keepSceneViews) return S_OK;
    gpu.wrapped.Reset();
    gpu.context->Flush();
    gpu.color.Reset();
    return S_OK;
}

HRESULT Shutdown()
{
    if (!Device()) return S_OK;
    DX_TRY(gpu.wrapped ? BeforeResize() : WaitIdle());
#ifndef RAYLINK_DX12_STANDALONE
    DX_TRY(RayLinkFsr::Shutdown());
#ifdef RAYLINK_NVIDIA
    DX_TRY(RayLinkNv::Shutdown());
#endif
#endif
    gpu = Graphics{};
    return S_OK;
}
#undef DX_TRY
}
