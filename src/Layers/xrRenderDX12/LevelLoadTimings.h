#pragma once

#ifdef RAYLINK_DX12
#include "../../xrCore/ShaderSourceCrcStats.h"
#include "../../xrCore/log.h"
#include "ShaderLoadTimings.h"
#include <chrono>

namespace dx12
{
class LevelLoadTimings
{
    using Clock = std::chrono::steady_clock;
    const Clock::time_point start = Clock::now();
    Clock::time_point phase{};
    ShaderSourceCrcStats crcBefore{}, crcAfter{};
    shader_load::Session materials;
    double shadersMs{}, geometryMs{}, visualsMs{}, detailsMs{}, worldMs{};

    static double ElapsedMs(Clock::time_point begin)
    {
        return std::chrono::duration<double, std::milli>(Clock::now() - begin).count();
    }

public:
    void BeginShaders()
    {
        materials.Begin();
        crcBefore = shaderSourceCrcStats();
        BeginPhase();
    }

    void EndShaders()
    {
        shadersMs = ElapsedMs(phase);
        crcAfter = shaderSourceCrcStats();
        materials.End();
    }

    // Keep title updates outside individual phase timings.
    void BeginPhase() { phase = Clock::now(); }
    void EndGeometry() { geometryMs = ElapsedMs(phase); }
    void EndVisuals() { visualsMs = ElapsedMs(phase); }
    void EndDetails() { detailsMs = ElapsedMs(phase); }
    void EndWorld() { worldMs = ElapsedMs(phase); }

    void Report(size_t slots) const
    {
        Msg("* [DX12-load] render_ms=%.3f shader_slots=%u shaders_ms=%.3f crc_fast=%d "
            "shader_thread_crc_calls=%llu shader_thread_crc_ms=%.3f geometry_ms=%.3f "
            "visuals_ms=%.3f details_ms=%.3f sectors_to_lights_ms=%.3f",
            ElapsedMs(start), unsigned(slots), shadersMs, int(crcAfter.fast),
            crcAfter.calls - crcBefore.calls, double(crcAfter.us - crcBefore.us) / 1000.0,
            geometryMs, visualsMs, detailsMs, worldMs);
        if (!materials.timing) return;
        const auto& s = materials.stats;
        Msg("* [DX12-shader-load] early_bump=%d early_reads=%u bump_waits=%u bump_wait_ms=%.3f "
            "texture_requests=%u texture_ms=%.3f vs_ps_hits=%u vs_ps_misses=%u variants=%u variants_ms=%.3f "
            "vs_ps_lookup_ms=%.3f",
            int(materials.early), s.earlyReads, s.bumpWait.calls, s.bumpWait.ms,
            s.textures.calls, s.textures.ms, s.requests - s.misses, s.misses, s.variants.calls, s.variants.ms,
            s.sourceLookup.ms);
        Msg("* [DX12-shader-stages] inclusive=1 cache_hits=%u cache_files=%u cache_read_ms=%.3f "
            "compile_calls=%u compile_ms=%.3f create_calls=%u create_ms=%.3f reflect_calls=%u reflect_ms=%.3f",
            s.generatedHits + s.packageHits, s.cache.calls, s.cache.ms,
            s.compile.calls, s.compile.ms, s.create.calls, s.create.ms, s.reflect.calls, s.reflect.ms);
        Msg("* [DX12-shader-cache] generated_hits=%u package_hits=%u absent=%u truncated=%u "
            "source_crc_miss=%u bytecode_crc_miss=%u cached_create_failed=%u compile_failed=%u "
            "compiled_create_failed=%u validate_calls=%u validate_ms=%.3f",
            s.generatedHits, s.packageHits, s.absent, s.truncated, s.sourceMismatch, s.bytecodeMismatch,
            s.rejected, s.compileFailures, s.compiledRejected, s.validate.calls, s.validate.ms);
    }
};

}

#define RL_LEVEL_LOAD(call) call
#else
#define RL_LEVEL_LOAD(call) ((void)0)
#endif
