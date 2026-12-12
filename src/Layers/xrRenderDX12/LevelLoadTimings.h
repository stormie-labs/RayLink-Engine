#pragma once

#ifdef RAYLINK_DX12
#include "../../xrCore/ShaderSourceCrcStats.h"
#include "../../xrCore/log.h"
#include "../../xrCDB/CollisionTravel.h"
#include "../../xrEngine/IGame_Level.h"
#include "ShaderLoadTimings.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <new>
#include <set>
#include <string>
#include <utility>

namespace dx12
{
// Capture the original level before LoadBegin. A replaced level must not
// receive any of the previous level's completion marks.
class LevelLoadMarks
{
    IGame_Level* const level = g_pGameLevel;
    bool shaderStarted{};

    bool Current() const { return level && level == g_pGameLevel; }

public:
    void BeginShaders()
    {
        shaderStarted = Current() && CDB::BeginShaderTable(*level->ObjectSpace.GetStaticModel());
    }

    void EndShaders()
    {
        if (shaderStarted && Current())
            CDB::EndShaderTable(*level->ObjectSpace.GetStaticModel());
    }

    void Geometry()
    {
        if (Current()) CDB::RecordGeometryFiles(*level->ObjectSpace.GetStaticModel());
    }

    void Visuals()
    {
        if (Current()) CDB::RecordVisualsChunk(*level->ObjectSpace.GetStaticModel());
    }
};

class LevelLoadTimings
{
    LevelLoadMarks marks;
    using Clock = std::chrono::steady_clock;
    const Clock::time_point start = Clock::now();
    Clock::time_point phase{};
    Clock::time_point shadersDone{};
    double beforeShadersMs{}, shadersToGeometryMs = -1.0;
    ShaderSourceCrcStats crcBefore{}, crcAfter{};
    shader_load::Session materials;
    shader_load::Cost slotsBuilt;
    using MaterialPairs = std::set<std::pair<std::string, std::string>>;
    std::unique_ptr<MaterialPairs> materialPairs;
    unsigned uniquePairs{};
    bool pairsUnavailable{};

    bool RepeatedPair(const char* shader, const char* textures)
    {
        if (pairsUnavailable) return false;
        try
        {
            if (!materialPairs) materialPairs = std::make_unique<MaterialPairs>();
            return !materialPairs->emplace(shader, textures).second;
        }
        catch (const std::bad_alloc&)
        {
            // Drop this optional metric for the entire table. Keep the slot timers.
            materialPairs.reset();
            pairsUnavailable = true;
            return false;
        }
    }
    shader_load::Cost repeatedPairs;
    long long slowestSlot = -1;
    double slowestMs{};
    double shadersMs{}, geometryMs{}, visualsMs{}, detailsMs{}, worldMs{};

    static double ElapsedMs(Clock::time_point begin)
    {
        return std::chrono::duration<double, std::milli>(Clock::now() - begin).count();
    }

public:
    // Nonempty slots only. This includes nested cache, compilation and texture costs.
    class MaterialSlot
    {
        LevelLoadTimings& load;
        unsigned slot;
        Clock::time_point begin{};
        bool repeated{};

    public:
        MaterialSlot(LevelLoadTimings& owner, unsigned index, const char* shader, const char* textures)
            : load(owner), slot(index)
        {
            if (!load.materials.timing) return;
            repeated = load.RepeatedPair(shader, textures);
            begin = Clock::now();
        }

        MaterialSlot(const MaterialSlot&) = delete;
        MaterialSlot& operator=(const MaterialSlot&) = delete;

        ~MaterialSlot()
        {
            if (!load.materials.timing) return;
            const double ms = ElapsedMs(begin);
            ++load.slotsBuilt.calls;
            load.slotsBuilt.ms += ms;
            if (repeated)
            {
                ++load.repeatedPairs.calls;
                load.repeatedPairs.ms += ms;
            }
            if (load.slowestSlot < 0 || ms > load.slowestMs)
            {
                load.slowestSlot = slot;
                load.slowestMs = ms;
            }
        }
    };

    void BeginShaders()
    {
        materials.Begin();
        if (materials.timing)
        {
            pairsUnavailable = false;
            repeatedPairs = {};
        }
        crcBefore = shaderSourceCrcStats();
        BeginPhase();
        if (materials.timing) beforeShadersMs = std::chrono::duration<double, std::milli>(phase - start).count();
        marks.BeginShaders();
    }

    void EndShaders()
    {
        marks.EndShaders();
        shadersMs = ElapsedMs(phase);
        crcAfter = shaderSourceCrcStats();
        materials.End();
        if (materials.timing)
        {
            shadersDone = Clock::now();
            uniquePairs = materialPairs ? unsigned(materialPairs->size()) : 0;
            materialPairs.reset();
        }
    }

    // Keep title updates outside individual phase timings.
    void BeginPhase() { phase = Clock::now(); }
    void EndGeometry()
    {
        geometryMs = ElapsedMs(phase);
        // Includes detail manager setup and the title update. Dedicated loads skip geometry.
        if (materials.timing)
            shadersToGeometryMs = std::chrono::duration<double, std::milli>(phase - shadersDone).count();
        marks.Geometry();
    }
    void EndVisuals() { visualsMs = ElapsedMs(phase); marks.Visuals(); }
    void EndDetails() { detailsMs = ElapsedMs(phase); }
    void EndWorld() { worldMs = ElapsedMs(phase); }

    void Report(size_t slots) const
    {
        // Correlate only within this renderer process. Reports may interleave.
        static std::atomic<unsigned long long> sequence{0};
        unsigned long long loadId = 0;
        char intervals[160]{};
        if (materials.timing)
        {
            do { loadId = sequence.fetch_add(1, std::memory_order_relaxed) + 1; } while (!loadId);
            std::snprintf(intervals, sizeof(intervals), " before_shaders_ms=%.3f shaders_to_geometry_ms=%.3f load_id=%llu",
                beforeShadersMs, shadersToGeometryMs, loadId);
        }
        Msg("* [DX12-load] render_ms=%.3f shader_slots=%u shaders_ms=%.3f crc_fast=%d "
            "shader_thread_crc_calls=%llu shader_thread_crc_ms=%.3f geometry_ms=%.3f "
            "visuals_ms=%.3f details_ms=%.3f sectors_to_lights_ms=%.3f%s",
            ElapsedMs(start), unsigned(slots), shadersMs, int(crcAfter.fast),
            crcAfter.calls - crcBefore.calls, double(crcAfter.us - crcBefore.us) / 1000.0,
            geometryMs, visualsMs, detailsMs, worldMs, intervals);
        if (!materials.timing) return;
        const auto& s = materials.stats;
        if (pairsUnavailable)
            Msg("* [DX12-material-pairs] pairs_unavailable=allocation load_id=%llu", loadId);
        else
            Msg("* [DX12-material-pairs] unique_pairs=%u repeated_pairs=%u repeated_ms=%.3f load_id=%llu",
                uniquePairs, repeatedPairs.calls, repeatedPairs.ms, loadId);
        Msg("* [DX12-shader-load] early_bump=%d early_reads=%u bump_waits=%u bump_wait_ms=%.3f "
            "texture_requests=%u texture_ms=%.3f vs_ps_hits=%u vs_ps_misses=%u variants=%u variants_ms=%.3f "
            "vs_ps_lookup_ms=%.3f material_calls=%u material_ms=%.3f slowest_slot=%lld slowest_ms=%.3f load_id=%llu",
            int(materials.early), s.earlyReads, s.bumpWait.calls, s.bumpWait.ms,
            s.textures.calls, s.textures.ms, s.requests - s.misses, s.misses, s.variants.calls, s.variants.ms,
            s.sourceLookup.ms, slotsBuilt.calls, slotsBuilt.ms, slowestSlot, slowestMs, loadId);
        Msg("* [DX12-shader-stages] inclusive=1 cache_hits=%u cache_files=%u cache_read_ms=%.3f "
            "compile_calls=%u compile_ms=%.3f create_calls=%u create_ms=%.3f reflect_calls=%u reflect_ms=%.3f load_id=%llu",
            s.generatedHits + s.packageHits, s.cache.calls, s.cache.ms,
            s.compile.calls, s.compile.ms, s.create.calls, s.create.ms, s.reflect.calls, s.reflect.ms, loadId);
        Msg("* [DX12-shader-cache] generated_hits=%u package_hits=%u absent=%u truncated=%u "
            "source_crc_miss=%u bytecode_crc_miss=%u cached_create_failed=%u compile_failed=%u "
            "compiled_create_failed=%u validate_calls=%u validate_ms=%.3f load_id=%llu",
            s.generatedHits, s.packageHits, s.absent, s.truncated, s.sourceMismatch, s.bytecodeMismatch,
            s.rejected, s.compileFailures, s.compiledRejected, s.validate.calls, s.validate.ms, loadId);
    }
};
}

#define RL_LEVEL_LOAD(call) call
#else
#define RL_LEVEL_LOAD(call) ((void)0)
#endif
