#pragma once
#include "Native/Frames.h"
#include "../../xrEngine/frame_move_trace.h"
#include "OpaqueWork.h"
#include "SunWork.h"
#include <atomic>
#include <memory>
#include <new>

namespace dx12::trace
{
enum class Part { Move, Portal, StaticView, DynamicView, Render, Output, Join, Sound,
    PreRender, Transforms, Bones, Game, LuaGC, Limit, Inactive, ServerWait, Count };
inline constexpr const char* names[] = {"move", "portal", "static", "dynamic", "render", "output",
    "join", "sound", "pre_render", "transforms", "bones", "game", "lua_gc", "limit", "inactive", "server_wait"};
static_assert(sizeof(names) / sizeof(*names) == unsigned(Part::Count));

inline UINT64 Now()
{
    LARGE_INTEGER tick;
    QueryPerformanceCounter(&tick);
    return tick.QuadPart;
}

struct Interval
{
    UINT64 queued{}, start{}, end{};
    DWORD thread{};
    void Start() { thread = GetCurrentThreadId(); start = Now(); }
};
struct Row
{
    UINT64 ticket{}, start{}, end{};
    DWORD frame{}, thread{};
    Interval parts[unsigned(Part::Count)]{};
    Interval passes[unsigned(native::Pass::Count)]{};
    MoveTime move[unsigned(MovePart::Count)]{};
    UINT64 luaSteps{}, luaTicks{}, luaLongest{};
    native::PassTimings gpu;
    opaque::Work opaque;
    sun_work::Work sun;
    double presentUs = -1, submitUs = -1, totalWaitUs = -1;
};

// One writer per interval. The engine publishes the current row before scheduling
// workers and joins them before ending the row. Only Request can run independently.
template<unsigned Count, unsigned Drain = 8>
class Capture
{
    static_assert(Count && Drain);
    enum class State { Idle, Requested, Active };
    std::atomic<State> state{State::Idle};
    std::unique_ptr<Row[]> rows;
    Row* current{};
    UINT64 first = 1;
    unsigned used{}, draining{};
public:
    bool Busy() const { return state.load() != State::Idle; }
    bool Request()
    {
        State idle = State::Idle;
        return state.compare_exchange_strong(idle, State::Requested);
    }
    Row* Begin(bool* allocationFailed = nullptr)
    {
        if (!rows)
        {
            if (state.load() != State::Requested) return nullptr;
            rows.reset(new (std::nothrow) Row[Count]);
            if (!rows)
            {
                if (allocationFailed) *allocationFailed = true;
                state = State::Idle;
                return nullptr;
            }
            state = State::Active;
        }
        if (used == Count) return nullptr;
        current = &rows[used];
        current->ticket = first + used;
        current->thread = GetCurrentThreadId();
        current->start = Now();
        ++used;
        return current;
    }
    Row* Current() const { return current; }
    bool End(DWORD frame)
    {
        if (!current) return used == Count && ++draining == Drain;
        current->end = Now();
        current->frame = frame;
        current = nullptr;
        return false;
    }
    void Receive(UINT64 ticket, const native::PassTimings& timing) noexcept
    {
        // Tickets never repeat across captures. A delayed fence cannot write
        // through a pointer to a previous capture or be attributed to a later frame.
        if (ticket >= first && ticket - first < used)
            rows[ticket - first].gpu = timing;
    }
    const Row* Rows() const { return rows.get(); }
    void Release()
    {
        first += used;
        used = draining = 0;
        current = nullptr;
        rows.reset();
        state = State::Idle;
    }
};

inline constexpr unsigned capacity = 3600;
inline Capture<capacity> capture;

// Only the parallel GC worker writes these fields before the frame join.
class LuaStep
{
    Row* row = capture.Current();
    UINT64 start = row ? Now() : 0;
public:
    ~LuaStep()
    {
        if (!row) return;
        const auto elapsed = Now() - start;
        ++row->luaSteps;
        row->luaTicks += elapsed;
        if (elapsed > row->luaLongest) row->luaLongest = elapsed;
    }
};

class Span
{
    Interval* interval;
    bool bindsMove;
public:
    Span(Row* row, Part part) : interval(row ? &row->parts[unsigned(part)] : nullptr),
        bindsMove(row && part == Part::Move)
    {
        if (bindsMove) activeMove = row->move;
        if (interval) interval->Start();
    }
    explicit Span(Part part) : Span(capture.Current(), part) {}
    Span(const Span&) = delete;
    Span& operator=(const Span&) = delete;
    ~Span()
    {
        if (interval) interval->end = Now();
        if (bindsMove) activeMove = nullptr;
    }
};

inline void Queue(Part part)
{
    if (auto* row = capture.Current()) row->parts[unsigned(part)].queued = Now();
}

inline void Receive(UINT64 ticket, const native::PassTimings& timing) noexcept
{
    capture.Receive(ticket, timing);
}
}
