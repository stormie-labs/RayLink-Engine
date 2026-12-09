#pragma once
#include "CollisionLoadTimings.h"
#include <atomic>

namespace collision_load
{
// Concurrent builds in this module share one scratch limit. A denied
// reservation leaves the original builder in charge of the entire hierarchy.
class CenterBudget
{
    inline static std::atomic<size_t> used{};

public:
    static constexpr size_t limit = 64u * 1024u * 1024u;

    static bool Reserve(size_t bytes)
    {
        size_t seen = used.load(std::memory_order_relaxed);
        while (bytes <= limit - seen)
            if (used.compare_exchange_weak(seen, seen + bytes, std::memory_order_relaxed)) return true;
        return false;
    }

    static void Release(size_t bytes) { used.fetch_sub(bytes, std::memory_order_relaxed); }
};

// Keep the original internal bounds, split planes, accumulation and primitive
// order. A no-leaf tree stores each terminal triangle as an index in its parent.
// The splitter stops at one primitive before consulting that terminal box.
class TriangleBuilder
{
    using Base = Opcode::AABBTreeOfTrianglesBuilder;
    struct Center { float axis[3]; };
    struct Packing : Base
    {
        bool omitTerminalBoxes{};

        bool ComputeGlobalBox(const udword* primitives, udword count, AABB& box) const override
        {
            if (count == 1 && omitTerminalBoxes && primitives) return true;
            return Base::ComputeGlobalBox(primitives, count, box);
        }
    };

    struct Cached final : Packing
    {
        Center* values{};
        size_t bytes{};

        float GetSplittingValue(udword index, udword axis) const override
        {
            return values[index].axis[axis];
        }

        void Clear()
        {
            if (!values) return;
            HeapFree(GetProcessHeap(), 0, values);
            values = nullptr;
            CenterBudget::Release(bytes);
        }

        ~Cached() override { Clear(); }
    };

    Opcode::LevelBuild* level;
    Packing original;
    Cached cached;

    void Configure(Packing& builder, const Opcode::OPCODECREATE& input) const
    {
        builder.omitTerminalBoxes = level && input.NoLeaf && !input.KeepOriginal && input.NbTris > 1;
        builder.mTriList = reinterpret_cast<const IndexedTriangle*>(input.Tris);
        builder.mVerts = input.Verts;
        builder.mRules = input.Rules;
        builder.mNbPrimitives = input.NbTris;
    }

    bool Prepare(const Opcode::OPCODECREATE& input, Opcode::LevelBuild& trace)
    {
        static const bool enabled = Enabled("RAYLINK_CDB_CENTERS");
        if (!enabled) return false;
        trace.centers = "budget";
        if (input.NbTris > CenterBudget::limit / sizeof(Center)) return false;
        const size_t bytes = size_t(input.NbTris) * sizeof(Center);
        if (!CenterBudget::Reserve(bytes)) return false;

        // The engine allocator can terminate on exhaustion. This optional
        // buffer needs a recoverable failure and is freed before tree packing.
        cached.values = static_cast<Center*>(HeapAlloc(GetProcessHeap(), 0, bytes));
        if (!cached.values)
        {
            CenterBudget::Release(bytes);
            trace.centers = "allocation";
            return false;
        }
        cached.bytes = bytes;
        Configure(cached, input);
        for (udword i = 0; i < input.NbTris; ++i)
            for (udword axis = 0; axis < 3; ++axis)
                cached.values[i].axis[axis] = cached.Base::GetSplittingValue(i, axis);
        trace.bytes = bytes;
        trace.centers = "used";
        return true;
    }

    Base& Select(const Opcode::OPCODECREATE& input)
    {
        if (level) level->checked = level->times.Mark();
        if (level && (input.Rules & Opcode::SPLIT_SPLATTERPOINTS) && Prepare(input, *level))
            return cached;
        Configure(original, input);
        return original;
    }

    Base& selected;

public:
    TriangleBuilder(const Opcode::OPCODECREATE& input, Opcode::LevelBuild* trace)
        : level(trace), selected(Select(input)) {}
    TriangleBuilder(const TriangleBuilder&) = delete;
    TriangleBuilder& operator=(const TriangleBuilder&) = delete;

    bool Split(Opcode::AABBTree& source);
    bool Pack(Opcode::AABBOptimizedTree& target, Opcode::AABBTree& source);
    void DestroyNodes(Opcode::AABBTree& source) { source.destroy(&selected); }
    void DetachInput()
    {
        level = nullptr;
        selected.mTriList = nullptr;
        selected.mVerts = nullptr;
    }
};
}
