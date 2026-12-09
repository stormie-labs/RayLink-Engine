#pragma once
#include <atomic>
#include "CollisionFailure.h"

namespace CDB
{
// Private allocation owned by MODEL. Keep the public model and the standalone
// Opcode tree layouts unchanged. The submission survives the worker until the
// first consumer claims it, including on an unsuccessful build.
struct ModelTree final : Opcode::OPCODE_Model
{
    std::atomic<u64> firstQuery{0};
    // Owned by this level only. The worker publishes the second tick after
    // queries can use the tree, independently of first-query diagnostics.
    u64 travelCopy = 0;
    std::atomic<u64> travelPublished{0};
    // The renderer can finish these stages while the worker is still busy.
    std::atomic<u64> travelShaderBegin{0}, travelShaderEnd{0};
    std::atomic<u64> travelGeometryFiles{0}, travelVisualsChunk{0};
    bool submitted = false;
    collision_failure::Code failure = collision_failure::Code::None;

    u64 TravelSample(const std::atomic<u64>& stamp, u64 after) const
    {
        const u64 tick = stamp.load();
        return tick && travelCopy > after ? tick : 0;
    }

    void Reject(collision_failure::Code cause)
    {
        // For a queued build the task join publishes this reason. Never
        // run crash handlers inside that build or publish a partial tree.
        if (!submitted) collision_failure::Stop(cause);
        failure = cause;
    }

    void CheckFailure(bool teardown) const
    {
        if (failure == collision_failure::Code::None) return;
        if (!teardown) collision_failure::Stop(failure);
        Msg("! Discarding unused level collision (0x%08X): %s", unsigned(failure),
            collision_failure::Describe(failure));
    }
};

// MODEL always allocates ModelTree. Queries need only the Opcode base.
// Recover the concrete owner for loading and deletion (nonvirtual base destructor).
inline ModelTree* LoadOwner(Opcode::OPCODE_Model* tree)
{
    return static_cast<ModelTree*>(tree);
}
}
