#include "Device.h"
#include "Native/Present.h"
#include "FrameTrace.h"
#include "FrameComparison.h"
#include "FrameLatency.h"
#include "Scene/Context.h"
#include "Scene/Recorder.h"
#include <d3d12sdklayers.h>
#include <dxgi1_6.h>
#include <chrono>
#include <memory>
#include <mutex>
#ifndef RAYLINK_DX12_STANDALONE
#include "PipelineTimings.h"
#include "../RayLinkFsr/Fsr.h"
#include "../RayLinkFsr/Settings.h"
#ifdef RAYLINK_NVIDIA
#include "../RayLinkNv/Nvidia.h"
#endif
#endif

namespace dx12
{
using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;
#define DX_TRY(call) do { const HRESULT result_ = (call); if (FAILED(result_)) return result_; } while (false)
namespace
{
// The console can run synchronously on a network or scheduler worker. Exchange
// only values here, never call the renderer or logger while holding this lock.
class FrameReports
{
    std::mutex mutex;
    FrameReport latest;
    FarSunTimings farSun;
    bool requested{};
    UINT remaining{};
    UINT64 afterSubmission{};
public:
    // Level load can reset these counters concurrently with Present.
    void SetFarSun(FarSunTimings value)
    {
        std::lock_guard<std::mutex> guard(mutex);
        farSun = value;
    }

    FrameReport Request()
    {
        std::lock_guard<std::mutex> guard(mutex);
        requested = true;
        return latest;
    }

    bool Publish(FrameReport report, UINT64 submitted)
    {
        std::lock_guard<std::mutex> guard(mutex);
        if (requested)
        {
            if (!remaining) afterSubmission = submitted;
            remaining = 600;
            requested = false;
        }
        else if (remaining) --remaining;
        if (!remaining || report.passes.submission <= afterSubmission) report.passes = {};
        report.farSun = farSun;
        latest = report;
        return remaining != 0;
    }

    void Reset()
    {
        std::lock_guard<std::mutex> guard(mutex);
        latest = {};
        farSun = {};
        requested = false;
        remaining = 0;
        afterSubmission = 0;
    }
};
FrameReports reports;

struct Graphics
{
    native::Presentation presentation;
    scene::Recorder recorder;
    ComPtr<scene::Context> context;
    ComPtr<scene::Image> color;
    OutputTimings timings;
    native::Frames::BarrierCounts barrierMark;
    unsigned treeInstances{}, treeDraws{};
    unsigned canopyInstances{}, canopyDraws{};
    bool samplePasses{};
    bool inLens{};
};
std::unique_ptr<Graphics> gpu;

double ElapsedUs(Clock::time_point start)
{
    return std::chrono::duration<double, std::micro>(Clock::now() - start).count();
}

HRESULT open(IUnknown* adapter, UINT flags, const char* store, scene::Context** device, scene::Context** context,
    D3D_FEATURE_LEVEL* level)
try
{
    if (gpu || !device || !context || !level) return E_INVALIDARG;
    *device = nullptr;
    *context = nullptr;
    if (flags & D3D11_CREATE_DEVICE_DEBUG)
    {
        ComPtr<ID3D12Debug> debug;
        DX_TRY(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)));
        debug->EnableDebugLayer();
    }
    ComPtr<ID3D12Device> native;
    DX_TRY(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&native)));
    ComPtr<ID3D12CommandQueue> queue;
    D3D12_COMMAND_QUEUE_DESC desc{};
    DX_TRY(native->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue)));
    auto next = std::make_unique<Graphics>();
    DX_TRY(next->recorder.Initialize(native.Get(), queue.Get(), 3, store));
    next->context.Attach(new scene::Context(next->recorder));
    DX_TRY(next->context->Initialize());
    *level = D3D_FEATURE_LEVEL_11_0; // The renderer selects SM5 shader permutations from this value.
    reports.Reset();
    gpu = std::move(next);
    DX_TRY(gpu->context.CopyTo(device));
    return gpu->context.CopyTo(context);
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}

ID3D12Device* Device() { return gpu ? gpu->recorder.Device() : nullptr; }
ID3D12CommandQueue* Queue() { return gpu ? gpu->recorder.Queue() : nullptr; }
scene::Context* SceneContext() { return gpu ? gpu->context.Get() : nullptr; }
scene::Image* SceneColor() { return gpu ? gpu->color.Get() : nullptr; }
DXGI_FORMAT SceneFormat() { return SceneColor() ? SceneColor()->Native()->GetDesc().Format : DXGI_FORMAT_UNKNOWN; }
OutputTimings GetOutputTimings() { return gpu ? gpu->timings : OutputTimings{}; }

FrameReport RequestFrameReport() { return reports.Request(); }

void SetFarSunTimings(unsigned frames, unsigned saved, unsigned reused, unsigned failures)
{
    reports.SetFarSun({frames, saved, reused, failures});
}

void RecordCanopyDraw(unsigned instances)
{
    compare::Observe(compare::Canopy);
    gpu->canopyInstances += instances;
    ++gpu->canopyDraws;
}

void RecordTreeShadowDraw(unsigned instances)
{
    gpu->treeInstances += instances;
    ++gpu->treeDraws;
}

void MarkPass(native::Pass pass, bool begin)
{
    // A lens renders the same stages before the main camera. Reusing the
    // main query slots would invalidate both samples in the same frame.
    if (gpu)
    {
        if (pass == native::Pass::Lens) gpu->inLens = begin;
        else if (gpu->inLens) return;
    }
    // Never open a list or wait just to place a diagnostic timestamp.
    auto* row = trace::capture.Current();
    if (row && UINT(pass) < UINT(native::Pass::Count))
    {
        if (pass == native::Pass::Sun) sun_work::Mark(&row->sun, begin);
        if (pass == native::Pass::Opaque)
        {
            if (begin) opaque::Begin();
            else row->opaque = opaque::End();
        }
        auto& span = row->passes[UINT(pass)];
        if (begin) span.Start();
        else span.end = trace::Now();
    }
    if (gpu && (gpu->samplePasses || row)) gpu->recorder.Frames().MarkPass(pass, begin);
}

// public API: hardware startup takes a DXGI adapter. The private initializer also serves software startup.
HRESULT Create(IDXGIAdapter1* adapter, UINT flags, scene::Context** device, scene::Context** context,
    D3D_FEATURE_LEVEL* level)
{
    char store[MAX_PATH]{};
#ifndef RAYLINK_DX12_STANDALONE
    if (!pipeline_time::PipelineStore(store, sizeof(store))) store[0] = 0;
#endif
    return open(adapter, flags, store, device, context, level);
}

HRESULT CreateHeadless(scene::Context** device, scene::Context** context, D3D_FEATURE_LEVEL* level)
{
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> adapter;
    DX_TRY(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
    DX_TRY(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter)));
    // The software device never draws the world and must not rewrite a hardware PSO cache.
    return open(adapter.Get(), 0, nullptr, device, context, level);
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
    return SUCCEEDED(CheckDisplays());
}

HRESULT CheckDisplays()
{
    // The launcher has no profile monitor. Every selectable adapter must work.
    ComPtr<IDXGIFactory2> factory;
    DX_TRY(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)));
    bool found = false;
    const HRESULT result = VisitDisplays(factory.Get(), [&](IDXGIAdapter1* adapter, IDXGIOutput*,
        HMONITOR, bool first) -> HRESULT
    {
        if (!first) return S_FALSE;
        ComPtr<ID3D12Device> probe;
        DX_TRY(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&probe)));
        found = true;
        return S_FALSE;
    });
    if (FAILED(result)) return result;
    return found ? S_OK : DXGI_ERROR_NOT_FOUND;
}

// desc keeps the flags the chain was created with: every ResizeBuffers passes them on.
HRESULT CreateSwapChain(IDXGIFactory2* factory, HWND window, DXGI_SWAP_CHAIN_DESC1& desc,
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC& fullscreen, IDXGISwapChain1** chain)
{
    if (!gpu) return E_UNEXPECTED;
    gpu->presentation = {};
    latency::Detach();
    desc.Flags |= latency::Flag();
    const auto waitable = [&](bool borrowed) {
        if (desc.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT)
            latency::Attach(*chain, borrowed);
    };
#ifndef RAYLINK_DX12_STANDALONE
#ifdef RAYLINK_NVIDIA
    const HRESULT nv = RayLinkNv::CreateSwapChain(Device(), Queue(), factory, window, desc, fullscreen, chain);
    if (SUCCEEDED(nv) && nv != S_FALSE) waitable(false);
    if (nv != S_FALSE) return nv;
#endif
    ComPtr<IDXGISwapChain4> proxy;
    const HRESULT xe = RayLinkFsr::CreateXeSSSwapChain(factory, window, desc, &fullscreen, Queue(), &proxy);
    if (FAILED(xe)) return xe;
    if (xe != S_FALSE)
    {
        if (!proxy) return E_UNEXPECTED;
        DX_TRY(proxy.CopyTo(chain));
        // XeSS returns a fresh wait handle, as the native DXGI chain does.
        waitable(false);
        return S_OK;
    }
    if (RayLinkFsr::CreateSwapChain(factory, window, desc, &fullscreen, Queue(), &proxy))
    {
        if (!proxy) return E_UNEXPECTED;
        DX_TRY(proxy.CopyTo(chain));
        // The frame generation proxy hands out an object of its own, which it signals as it presents.
        waitable(true);
        return S_OK;
    }
#endif
    HRESULT hr = factory->CreateSwapChainForHwnd(Queue(), window, &desc, &fullscreen, nullptr, chain);
    if (FAILED(hr) && (desc.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT))
    {
        // A system without the waitable object keeps DXGI's limit inside Present.
        desc.Flags &= ~UINT(DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT);
        hr = factory->CreateSwapChainForHwnd(Queue(), window, &desc, &fullscreen, nullptr, chain);
    }
    if (SUCCEEDED(hr))
    {
        gpu->presentation.AttachNative(desc.Flags);
        waitable(false);
    }
    return hr;
}

HRESULT CreateColor(IDXGISwapChain1* chain, scene::Image** texture)
{
    if (!gpu || !chain || !texture || gpu->color) return E_INVALIDARG;
    DXGI_SWAP_CHAIN_DESC1 swap{};
    DX_TRY(chain->GetDesc1(&swap));
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = swap.Width;
    desc.Height = swap.Height;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = swap.Format;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    DX_TRY(gpu->context->CreateTexture2D(&desc, nullptr, &gpu->color));
    return gpu->color.CopyTo(texture);
}

HRESULT Submit(IDXGISwapChain1* chain)
{
    if (!SceneColor() || !chain) return DXGI_ERROR_INVALID_CALL;
    DX_TRY(gpu->context->Status());
    ComPtr<IDXGISwapChain3> swap;
    DX_TRY(chain->QueryInterface(IID_PPV_ARGS(&swap)));
    ComPtr<ID3D12Resource> output;
    DX_TRY(swap->GetBuffer(swap->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&output)));

    // The renderer samples the composed color for captures and secondary views. Its
    // identity survives flips, while the provider may rotate the display image.
    auto& rec = gpu->recorder;
    DX_TRY(rec.Begin());
    auto& frames = rec.Frames();
    DX_TRY(frames.KeepAlive(output.Get()));
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Transition = {output.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
        D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST};
    {
        native::Frames::Batch pair(frames);
        DX_TRY(gpu->color->Surface().Transition(frames, D3D12_RESOURCE_STATE_COPY_SOURCE));
        frames.Barrier(barrier);
    }
    rec.List()->CopyResource(output.Get(), gpu->color->Native());
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    frames.Barrier(barrier);
    gpu->timings.waitUs = frames.LastWaitMs() * 1000.0;
    gpu->timings.gpuBatchUs = frames.LastGpuMs() * 1000.0;
    const auto barriers = frames.Barriers();
    gpu->timings.barrierCalls = barriers.calls - gpu->barrierMark.calls;
    gpu->timings.barriers = barriers.barriers - gpu->barrierMark.barriers;
    gpu->barrierMark = barriers;
    if (auto* row = trace::capture.Current()) frames.FinishPasses(row->ticket, trace::Receive);
    else if (gpu->samplePasses) frames.FinishPasses();
    const auto start = Clock::now();
    DX_TRY(rec.Submit(false));
    gpu->timings.submitUs = ElapsedUs(start);
    return S_OK;
}

HRESULT Present(IDXGISwapChain1* chain, UINT interval, UINT flags)
{
#ifndef RAYLINK_DX12_STANDALONE
    DX_TRY(RayLinkFsr::BeforePresent());
#endif
    DX_TRY(Submit(chain));
#ifndef RAYLINK_DX12_STANDALONE
    DX_TRY(RayLinkFsr::BeforeSwapPresent(flags));
#endif
#ifdef RAYLINK_NVIDIA
    DX_TRY(RayLinkNv::PresentStart());
#endif
    const auto start = Clock::now();
    const HRESULT status = gpu->presentation.Show(interval, flags,
        [&](UINT options) { return chain->Present(interval, options); });
#ifndef RAYLINK_DX12_STANDALONE
    RayLinkFsr::AfterSwapPresent(status, flags);
#endif
    if (compare::run)
    {
        ++compare::outputs;
        compare::presented = status == S_OK && !(flags & DXGI_PRESENT_TEST) ? trace::Now() : 0;
    }
    gpu->timings.presentUs = ElapsedUs(start);
    if (status == S_OK && !(flags & DXGI_PRESENT_TEST)) latency::Presented();
#ifdef RAYLINK_NVIDIA
    RayLinkNv::PresentEnd();
#endif
    if (SUCCEEDED(status))
    {
        auto& frames = gpu->recorder.Frames();
        FrameReport report;
        if (auto* row = trace::capture.Current())
        {
            row->presentUs = gpu->timings.presentUs;
            row->submitUs = gpu->timings.submitUs;
            row->totalWaitUs = frames.TotalWaitMs() * 1000.0;
        }
        report.available = true;
        report.output = gpu->timings;
        report.fenceWaits = frames.WaitTotals();
        report.treeInstances = gpu->treeInstances;
        report.treeDraws = gpu->treeDraws;
        gpu->treeInstances = gpu->treeDraws = 0;
        report.canopyInstances = gpu->canopyInstances;
        report.canopyDraws = gpu->canopyDraws;
        gpu->canopyInstances = gpu->canopyDraws = 0;
        report.passes = frames.LastPasses();
#ifndef RAYLINK_DX12_STANDALONE
        if (pipeline_time::enabled && !(flags & DXGI_PRESENT_TEST)) pipeline_time::ReportFrame();
        report.temporalGpuUs = RayLinkFsr::temporalGpuUs;
        report.temporalWaitUs = RayLinkFsr::temporalWaitUs;
        report.proxyWaitUs = RayLinkFsr::proxyWaitUs;
#endif
        gpu->samplePasses = reports.Publish(report, frames.LastSubmission());
    }
    return status;
}

HRESULT WaitIdle()
{
    if (!gpu) return S_OK;
    DX_TRY(gpu->recorder.Submit(false));
    return gpu->recorder.Frames().WaitIdle();
}

HRESULT BeforeResize(bool keepSceneViews)
{
    compare::Cancel();
    if (!gpu) return S_OK;
    reports.Reset();
    gpu->samplePasses = false;
    if (!keepSceneViews) gpu->context->ClearState();
    DX_TRY(WaitIdle());
#ifndef RAYLINK_DX12_STANDALONE
    DX_TRY(keepSceneViews ? RayLinkFsr::Suspend() : RayLinkFsr::BeforeResize());
#endif
    if (!keepSceneViews) gpu->color.Reset();
    return S_OK;
}

HRESULT Shutdown()
{
    latency::Detach();
    if (!gpu) return S_OK;
    DX_TRY(BeforeResize());
#ifndef RAYLINK_DX12_STANDALONE
    DX_TRY(RayLinkFsr::Shutdown());
#ifdef RAYLINK_NVIDIA
    DX_TRY(RayLinkNv::Shutdown());
#endif
#endif
    gpu.reset();
    return S_OK;
}
#undef DX_TRY
}
