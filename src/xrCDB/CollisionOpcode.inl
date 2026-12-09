// Compiled once in OPC_Model.cpp. Keep the original entry point and
// pass context explicitly so overlapping level and ordinary builds stay isolated.
#include "CollisionBuild.h"
#include <optional>

bool Opcode::OPCODE_Model::Build(const Opcode::OPCODECREATE& create)
{
    return BuildWithContext(create, nullptr);
}

namespace collision_load
{
bool TriangleBuilder::Split(Opcode::AABBTree& source)
{
    if (level) level->prepared = level->times.Mark();
    const bool ok = source.Build(&selected);
    if (level) level->split = level->times.Mark();
    // Centers are scratch. The selected builder still owns the nodes used by Pack.
    cached.Clear();
    return ok;
}

bool TriangleBuilder::Pack(Opcode::AABBOptimizedTree& target, Opcode::AABBTree& source)
{
    if (!target.Build(&source)) return false;
    if (level) level->packed = level->times.Mark();
    return true;
}

// Only this type is ever published through GetSourceTree. AABBTree has no
// virtual destructor, so recover the concrete owner before freeing it.
struct RetainedSource : Opcode::AABBTree
{
    TriangleBuilder builder;

    RetainedSource(const Opcode::OPCODECREATE& input, Opcode::LevelBuild* level)
        : builder(input, level) {}
    ~RetainedSource() { builder.DestroyNodes(*this); }
};

static void ReleaseSource(Opcode::AABBTree*& source)
{
    auto* owner = static_cast<RetainedSource*>(source);
    CDELETE(owner);
    source = nullptr;
}

class SourceBuild
{
    Opcode::AABBTree*& published;
    Opcode::AABBOptimizedTree*& target;
    Opcode::AABBTree* temporary{};
    std::optional<TriangleBuilder> local;
    RetainedSource* retained{};
    bool complete{};

public:
    SourceBuild(Opcode::AABBTree*& source, Opcode::AABBOptimizedTree*& packed)
        : published(source), target(packed)
    {
        // Validation precedes replacement. A failed replacement leaves no
        // partially packed tree or pointers into the previous node pool.
        ReleaseSource(published);
        CDELETE(target);
    }

    ~SourceBuild()
    {
        CDELETE(temporary);
        CDELETE(retained);
        if (!complete) CDELETE(target);
    }

    bool Split(const Opcode::OPCODECREATE& input, Opcode::LevelBuild* level)
    {
        if (input.KeepOriginal)
        {
            retained = CNEW(RetainedSource)(input, level);
            return retained && retained->builder.Split(*retained);
        }
        temporary = CNEW(Opcode::AABBTree)();
        return temporary && local.emplace(input, level).Split(*temporary);
    }

    bool Pack()
    {
        if (!target) return false;
        if (retained)
        {
            if (!retained->builder.Pack(*target, *retained)) return false;
            retained->builder.DetachInput();
            published = retained;
            retained = nullptr;
        }
        else
        {
            if (!local->Pack(*target, *temporary)) return false;
            local->DestroyNodes(*temporary);
            CDELETE(temporary);
        }
        complete = true;
        return true;
    }
};
}
