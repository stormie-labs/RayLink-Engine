#pragma once
#include <windows.h>

// xrGame is shared by renderers. Only the DX12 frame probe binds a destination,
// on the thread running FrameMove and only for the lifetime of that interval.
namespace dx12::trace
{
enum class MovePart { ClientReceive, GameEvents, SpawnEvents, LevelInherited, SpawnSortWait, SpawnSort, Count };
struct MoveTime
{
    UINT64 ticks{};
    bool measured{};
    void Add(UINT64 elapsed) { measured = true; ticks += elapsed; }
};
inline thread_local MoveTime* activeMove = nullptr;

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
}
#define RL_MOVE_CALL(part, call) (dx12::trace::MoveCall{dx12::trace::MovePart::part}, (call))
