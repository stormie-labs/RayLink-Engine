#pragma once
#include <windows.h>

// xrGame is shared by renderers. Only the DX12 frame probe binds a destination,
// on the thread running FrameMove and only for the lifetime of that interval.
namespace dx12::trace
{
enum class MovePart { ClientReceive, GameEvents, SpawnEvents, LevelInherited, SpawnSortWait, SpawnSort, Objects, Scheduler,
    SchedulerActor, SchedulerBinder, SchedulerOther, Count };
struct MoveTime
{
    UINT64 ticks{};
    bool measured{};
    void Add(UINT64 elapsed) { measured = true; ticks += elapsed; }
};
inline thread_local MoveTime* activeMove = nullptr;

// Charge nested object and scheduler calls to the innermost scope only.
// The existing level timers stay inclusive and use the same QPC clock.
class MoveWork
{
    inline static thread_local MoveWork* current = nullptr;
    MoveTime* target = nullptr;
    MoveTime* detail;
    const void* actor;
    MoveWork* parent;
    LARGE_INTEGER start;

    void Charge(LARGE_INTEGER end)
    {
        const UINT64 elapsed = end.QuadPart - start.QuadPart;
        target->Add(elapsed);
        if (detail) detail->Add(elapsed);
    }

public:
    // Scheduler remains the old total. Its disjoint details use the very same
    // tick intervals. An object update suspends both until its scope returns.
    explicit MoveWork(MovePart part, const void* owner = nullptr)
    {
        if (!activeMove) return;
        parent = current;
        MoveTime* scheduler = activeMove + unsigned(MovePart::Scheduler);
        if (part == MovePart::SchedulerActor || part == MovePart::SchedulerBinder)
        {
            if (!parent || parent->target != scheduler || !owner) return;
            if (part == MovePart::SchedulerBinder && parent->actor != owner) return;
            target = scheduler;
            detail = activeMove + unsigned(part);
            actor = owner;
        }
        else
        {
            target = activeMove + unsigned(part);
            detail = target == scheduler ? activeMove + unsigned(MovePart::SchedulerOther) : nullptr;
            actor = nullptr;
        }
        QueryPerformanceCounter(&start);
        if (parent) parent->Charge(start);
        current = this;
    }
    MoveWork(const MoveWork&) = delete;
    MoveWork& operator=(const MoveWork&) = delete;
    ~MoveWork()
    {
        if (!target) return;
        LARGE_INTEGER end;
        QueryPerformanceCounter(&end);
        Charge(end);
        current = parent;
        if (parent) parent->start = end;
    }
};

class MoveCall
{
    MoveTime* target;
    LARGE_INTEGER start{};
public:
    explicit MoveCall(MovePart part) : target(activeMove ? activeMove + unsigned(part) : nullptr)
    {
        if (target) QueryPerformanceCounter(&start);
    }
    MoveCall(const MoveCall&) = delete;
    MoveCall& operator=(const MoveCall&) = delete;
    ~MoveCall() { Stop(); }
    void Stop()
    {
        if (!target) return;
        LARGE_INTEGER end;
        QueryPerformanceCounter(&end);
        target->Add(end.QuadPart - start.QuadPart);
        target = nullptr;
    }
};
// Keep the scope outside the binder's exception handler. This includes route checks.
template <typename Call>
inline void ActorBinderDispatch(const void* owner, Call call)
{
    if (!activeMove) return call();
    MoveWork dispatch(MovePart::SchedulerBinder, owner);
    call();
}
}
#define RL_MOVE_CALL(part, call) (dx12::trace::MoveCall{dx12::trace::MovePart::part}, (call))
