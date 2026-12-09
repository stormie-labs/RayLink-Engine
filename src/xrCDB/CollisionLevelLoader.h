#pragma once
#include "CollisionModel.h"
#include "CollisionLoadTimings.h"
#include "CollisionTravel.h"

namespace CDB
{
// One reader owns the copy/remap phase. Only the timestamps cross the task
// boundary by value. Geometry and the first-consumer timestamp belong to MODEL.
struct LevelLoader
{
    collision_load::LoadTimes times;

    void Copy(MODEL& model, Fvector* vertices, u32 vertexCount, TRI* triangles, u32 triangleCount,
        build_callback* callback)
    {
        times.vertices = vertexCount;
        times.triangles = triangleCount;
        static const bool travel = collision_load::Enabled("RAYLINK_TRAVEL_TIMINGS");
        const u64 copy = travel ? collision_load::Tick() : 0;
        times.copying = times.Mark();
        model.build_arrays(vertices, vertexCount, triangles, triangleCount);
        times.copied = times.Mark();
        LoadOwner(model.tree)->travelCopy = copy;
        if (callback) callback(model.get_verts(), vertexCount, model.get_tris(), triangleCount, nullptr);
        times.remapped = times.Mark();
    }

    static const ModelTree* PublishedTree(const MODEL& model)
    {
        const auto state = model.status.load();
        return (state == MODEL::S_READY || state == MODEL::S_TIMED_READY) ? LoadOwner(model.tree) : nullptr;
    }

    // The level loader owns the model from Copy through renderer loading.
    // S_BUILD already has a stable tree owner, even while collision is pending.
    static ModelTree* RenderOwner(const MODEL& model)
    {
        return model.status.load() == MODEL::S_INIT ? nullptr : LoadOwner(model.tree);
    }

    void Queue(MODEL& model)
    {
        const DWORD owner = GetCurrentThreadId();
        times.queued = times.Mark();
        LoadOwner(model.tree)->firstQuery.store(times.queued);
        LoadOwner(model.tree)->submitted = true;
        model.async_cform_load.run([&model, owner, input = times]()
        {
            if (owner != GetCurrentThreadId()) { PROF_THREAD("X-Ray PPL Thread") }
            PROF_EVENT("Async cform tree build");
            Opcode::LevelBuild level(input);
            model.BuildTree(&level);
            // Destruction joins this task even after publication. A rejected
            // build returns too, but leaves the model in S_BUILD.
            if (LoadOwner(model.tree)->travelCopy && PublishedTree(model))
                LoadOwner(model.tree)->travelPublished.store(collision_load::Tick());
        });
    }
};

// This private loader is compiled only in xr_area.cpp. Other translation
// units include CollisionTravel.h and never see the tree internals.
u64 TravelCollisionReady(const MODEL& model, u64 after)
{
    const ModelTree* tree = LevelLoader::PublishedTree(model);
    return tree ? tree->TravelSample(tree->travelPublished, after) : 0;
}

bool BeginShaderTable(MODEL& model)
{
    auto* tree = LevelLoader::RenderOwner(model);
    if (!tree || !tree->travelCopy) return false;
    u64 empty = 0;
    if (tree->travelShaderBegin.compare_exchange_strong(empty, collision_load::Tick())) return true;
    // Two tables on one model cannot be attributed independently. Invalidate
    // both instead of combining the old end with a new start.
    tree->travelShaderBegin.store(~u64(0));
    return false;
}

void EndShaderTable(MODEL& model)
{
    auto* tree = LevelLoader::RenderOwner(model);
    if (!tree || !tree->travelShaderBegin.load()) return;
    u64 empty = 0;
    if (!tree->travelShaderEnd.compare_exchange_strong(empty, collision_load::Tick()))
        tree->travelShaderBegin.store(~u64(0));
}

ShaderTableTimes TravelShaderTable(const MODEL& model, u64 after)
{
    const auto* tree = LevelLoader::RenderOwner(model);
    if (!tree || tree->travelCopy <= after) return {};
    const u64 end = tree->travelShaderEnd.load();
    const u64 begin = tree->travelShaderBegin.load();
    if (begin < tree->travelCopy || begin > end) return {};
    return {begin, end};
}

void RecordGeometryFiles(MODEL& model)
{
    auto* tree = LevelLoader::RenderOwner(model);
    if (tree && tree->travelCopy) tree->travelGeometryFiles.store(collision_load::Tick());
}

u64 TravelGeometryFiles(const MODEL& model, u64 after)
{
    const auto* tree = LevelLoader::RenderOwner(model);
    return tree ? tree->TravelSample(tree->travelGeometryFiles, after) : 0;
}

void RecordVisualsChunk(MODEL& model)
{
    auto* tree = LevelLoader::RenderOwner(model);
    if (tree && tree->travelCopy) tree->travelVisualsChunk.store(collision_load::Tick());
}

u64 TravelVisualsChunk(const MODEL& model, u64 after)
{
    const auto* tree = LevelLoader::RenderOwner(model);
    return tree ? tree->TravelSample(tree->travelVisualsChunk, after) : 0;
}
}
