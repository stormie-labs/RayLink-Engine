#pragma once

#define RAYLINK_FSR_CONSOLE
#include "Settings.h"
#undef RAYLINK_FSR_CONSOLE

class CCC_ActiveEffect final : public CCC_Token
{
public:
    using CCC_Token::CCC_Token;
    void Execute(LPCSTR) override { Msg("%s is read-only", Name()); }
    void Save(IWriter*) override {}
};

class CCC_EffectCapability final : public CCC_Integer
{
public:
    using CCC_Integer::CCC_Integer;
    void Execute(LPCSTR) override { Msg("%s is read-only", Name()); }
    void Save(IWriter*) override {}
};

#ifdef RAYLINK_DX12
#include "../xrRenderDX12/Device.h"
#include "../xrRenderDX12/FrameTrace.h"
#include "../xrRenderDX12/ComparisonCommands.h"
#include "../xrRenderDX12/FrameLatency.h"
class CCC_FrameProbe final : public IConsole_Command
{
public:
    explicit CCC_FrameProbe(LPCSTR name) : IConsole_Command(name) { bEmptyArgsHandled = TRUE; }
    void Save(IWriter*) override {}
    void Execute(LPCSTR) override
    {
        if (g_dedicated_server) { Msg("* [frame-probe] unavailable on server"); return; }
        std::lock_guard<std::mutex> lock(dx12::compare::commands);
        const bool series = !strcmp(Name(), "r4_frame_series");
        if (dx12::compare::Busy() || !dx12::trace::capture.Request(series)) { Msg("* [frame-probe] already running"); return; }
        if (series) { Msg("* [frame-series] requested 120 seconds"); return; }
        Msg("* [frame-probe] requested %u frames", dx12::trace::capacity);
    }
};

class CCC_FrameTimes final : public IConsole_Command
{
public:
    explicit CCC_FrameTimes(LPCSTR name) : IConsole_Command(name) { bEmptyArgsHandled = TRUE; }
    void Save(IWriter*) override {}
    void Execute(LPCSTR) override
    {
        if (g_dedicated_server)
        {
            Msg("* DX12 frame timings unavailable on a dedicated server");
            return;
        }
        const auto report = dx12::RequestFrameReport();
        if (!report.available)
        {
            Msg("* DX12 frame timings unavailable until the first Present");
            return;
        }
        const auto& t = report.output;
        Msg("* DX12 CPU us (latest) batch fence %.0f, submit %.0f, Present %.0f, temporal slot %d, FG drain %d",
            t.waitUs, t.submitUs, t.presentUs, report.temporalWaitUs, report.proxyWaitUs);
        Msg("* DX12 GPU us (last completed per pass) scene batch %.0f, temporal %d",
            t.gpuBatchUs, report.temporalGpuUs);
        Msg("* DX12 barriers (latest output, scene recorder): calls %llu, barriers %llu",
            t.barrierCalls, t.barriers);
        const auto& latency = dx12::latency::counters;
        if (latency.attached)
        {
            const unsigned waits = latency.waits, timeouts = latency.timeouts;
            Msg("* DX12 frame latency %u: waits %u, timeouts %u, pauses %u, failed %d, wait us last %.0f mean %.0f max %.0f",
                latency.limit.load(), waits, timeouts, latency.pauses.load(), int(latency.failed.load()),
                latency.lastUs.load(), waits + timeouts ? latency.totalUs.load() / (waits + timeouts) : 0.0,
                latency.longestUs.load());
        }
        else
            Msg("* DX12 frame latency: no waitable object, Present limits the queue");
        using dx12::native::FenceWait;
        const auto& reuse = report.fenceWaits.For(FenceWait::Allocator);
        const auto& readback = report.fenceWaits.For(FenceWait::Readback);
        const auto& sync = report.fenceWaits.For(FenceWait::Synchronize);
        const auto& drain = report.fenceWaits.For(FenceWait::Drain);
        Msg("* DX12 scene fence totals (count/ms): allocator %llu/%.2f, readback %llu/%.2f, sync %llu/%.2f, drain %llu/%.2f",
            reuse.calls, reuse.milliseconds, readback.calls, readback.milliseconds,
            sync.calls, sync.milliseconds, drain.calls, drain.milliseconds);
        const auto& passes = report.passes;
        using dx12::native::Pass;
        if (passes.submission)
        {
            Msg("* DX12 GPU us (output fence %llu, -1 unavailable) opaque %.0f, HUD/LOD/details %.0f, sun %.0f, lights %.0f, combine %.0f",
                passes.submission, passes.Us(Pass::Opaque), passes.Us(Pass::Details),
                passes.Us(Pass::Sun), passes.Us(Pass::Lights), passes.Us(Pass::Combine));
            if (passes.Us(Pass::Lens) >= 0)
                Msg("* DX12 lens GPU us %.0f", passes.Us(Pass::Lens));
            Msg("* DX12 combine GPU us: lighting/AO %.0f, reflections/forward %.0f, atmosphere %.0f, blur/bloom %.0f, final %.0f",
                passes.Us(Pass::Lighting), passes.Us(Pass::Reflections), passes.Us(Pass::Atmosphere),
                passes.Us(Pass::Blur), passes.Us(Pass::Final));
            Msg("* DX12 contact GPU us: sun %.0f, local %.0f",
                passes.Us(Pass::Contact), passes.Us(Pass::LocalContact));
            Msg("* DX12 combine detail GPU us: AO %.0f, indirect %.0f, water %.0f, AA %.0f, post %.0f",
                passes.Us(Pass::Ambient), passes.Us(Pass::Indirect), passes.Us(Pass::Water),
                passes.Us(Pass::Antialias), passes.Us(Pass::Post));
        }
        else
            Msg("* DX12 GPU pass timing armed for 600 outputs, repeat r4_frame_times after a few frames");
        Msg("* DX12 eligible sun trees: %u instances, %u draws", report.treeInstances, report.treeDraws);
        Msg("* DX12 grouped colour trees: %u instances, %u draws", report.canopyInstances, report.canopyDraws);
        const auto& sun = report.farSun;
        Msg("* DX12 far sun: frames %u, saved %u, reused %u, failures %u",
            sun.frames, sun.saved, sun.reused, sun.failures);
    }
};
#endif

static void RegisterTemporalCommands()
{
    CMD3(CCC_Token, "r4_upscaler", &RayLinkFsr::upscaler, RayLinkFsr::upscalers);
    CMD3(CCC_Token, "r4_upscaler_quality", &RayLinkFsr::quality, RayLinkFsr::qualities);
    CMD4(CCC_Float, "r4_upscaler_sharpness", &RayLinkFsr::sharpness, 0.f, 1.f);
    CMD3(CCC_Token, "r4_framegen", &RayLinkFsr::framegen, RayLinkFsr::generators);
    CMD3(CCC_Token, "r4_reflex", &RayLinkFsr::reflex, RayLinkFsr::reflexModes);
    CMD4(CCC_Integer, "r4_dlss_multiplier", &RayLinkFsr::dlssMultiplier, 2, 6);
    CMD3(CCC_ActiveEffect, "r4_upscaler_active", &RayLinkFsr::upscaleActive, RayLinkFsr::upscalers);
    CMD3(CCC_ActiveEffect, "r4_framegen_active", &RayLinkFsr::generationActive, RayLinkFsr::generators);
    CMD3(CCC_ActiveEffect, "r4_reflex_active", &RayLinkFsr::reflexActive, RayLinkFsr::reflexModes);
#ifdef RAYLINK_DX12
    CMD1(CCC_FrameTimes, "r4_frame_times");
    CMD4(CCC_Integer, "r4_frame_latency", &dx12::latency::frames, 0, 3); // applied when the game starts again
    CMD1(CCC_FrameProbe, "r4_frame_probe");
    CMD1(CCC_FrameProbe, "r4_frame_series");
    CMD1(CCC_FrameCompare, "r4_frame_compare");
    CMD4(CCC_EffectCapability, "r4_fg_wait_us", &RayLinkFsr::proxyWaitUs, 0, INT_MAX);
    CMD4(CCC_EffectCapability, "r4_temporal_gpu_us", &RayLinkFsr::temporalGpuUs, 0, INT_MAX);
    CMD4(CCC_EffectCapability, "r4_temporal_wait_us", &RayLinkFsr::temporalWaitUs, 0, INT_MAX);
#endif
    CMD4(CCC_EffectCapability, "r4_nvidia_build", &RayLinkFsr::nvidiaBuild, 0, 1);
    CMD4(CCC_EffectCapability, "r4_dlss_available", &RayLinkFsr::dlssAvailable, 0, 1);
    CMD4(CCC_EffectCapability, "r4_xess_available", &RayLinkFsr::xessAvailable, 0, 1);
    CMD4(CCC_EffectCapability, "r4_xess_fg_available", &RayLinkFsr::xessFgAvailable, 0, 1);
    CMD4(CCC_EffectCapability, "r4_dlss_fg_max", &RayLinkFsr::dlssFgMax, 0, 6);
    CMD4(CCC_EffectCapability, "r4_reflex_available", &RayLinkFsr::reflexAvailable, 0, 1);
}
