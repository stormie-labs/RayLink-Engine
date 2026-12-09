// Compiled once in xrCDB.cpp. Both the direct caller and the level worker
// use the same build. Only the worker has a level report and deferred failures.
#include "CollisionModel.h"
#include "CollisionLoadTimings.h"
#include "CollisionIndices.h"
#include <climits>

namespace CDB
{
void MODEL::build_tree()
{
    BuildTree(nullptr);
}

static bool BuildIndexed(ModelTree& tree, Opcode::OPCODECREATE input, const TRI* triangles,
    Opcode::LevelBuild* level)
{
    const size_t count = input.NbTris;
    auto indices = AllocateIndices(count <= INT_MAX ? static_cast<int>(count) : 0);
    if (!indices)
    {
        tree.Reject(collision_failure::Code::Indices);
        return false;
    }
    u32* next = indices.get();
    for (size_t i = 0; i < count; ++i)
    {
        *next++ = triangles[i].verts[0];
        *next++ = triangles[i].verts[1];
        *next++ = triangles[i].verts[2];
    }
    input.Tris = indices.get();
    if (level) level->indexed = level->times.Mark();
    const bool built = tree.BuildWithContext(input, level);
    indices.reset();
    if (!built)
    {
        tree.Reject(collision_failure::Code::Tree);
        return false;
    }
    if (level) level->Complete(true);
    return true;
}

void MODEL::BuildTree(Opcode::LevelBuild* level)
{
    using namespace Opcode;
    PROF_EVENT("CDB::MODEL::BuildTree");

    // Build a non quantized no-leaf tree
    OPCODECREATE OPCC{};
    OPCC.NbTris = tris_count;
    OPCC.NbVerts = verts_count;
    OPCC.Verts = (Point*)verts;
    OPCC.Rules = SPLIT_COMPLETE | SPLIT_SPLATTERPOINTS | SPLIT_GEOMCENTER;
    OPCC.NoLeaf = true;
    OPCC.Quantized = false;

    auto& owner = *LoadOwner(tree);
    if (!BuildIndexed(owner, OPCC, tris, level)) return;
    // Publish last. A ready consumer may immediately read the tree.
    status = owner.firstQuery.load() ? S_TIMED_READY : S_READY;
}

void MODEL::WaitForTree(u32 observed, bool teardown)
{
    collision_load::Observe(observed == S_INIT ? nullptr : LoadOwner(tree), async_cform_load,
        observed == S_READY || observed == S_TIMED_READY, teardown);
    if (status == S_TIMED_READY) status = S_READY;
}

// Even a published tree may have a worker finishing its travel report.
void MODEL::ReleaseTree()
{
    const auto observed = status.load();
    if (observed != S_READY || (tree && LoadOwner(tree)->submitted)) WaitForTree(observed, true);
    status = S_INIT;
    auto* owner = LoadOwner(tree);
    CDELETE(owner);
    tree = nullptr;
}
}
