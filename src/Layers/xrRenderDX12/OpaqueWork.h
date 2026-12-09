#pragma once
#include <chrono>
#include <cstddef>
#include <cstdint>

namespace dx12::opaque
{
// Main-thread wall times. Recording includes graphics pipeline creation.
// A worker may sort concurrently. Only the exposed wait belongs to this thread.
struct Queue
{
    std::int64_t packets{}, sortNs{}, recordNs{};
};

struct Work
{
    Queue statics, dynamics;
    std::int64_t waits{}, waitNs{}, creates{}, createNs{}, maxCreateNs{};
    // Scene commands recorded on this thread. A preparation may reuse the
    // already bound object, and creating a PSO is only one possible selection.
    std::int64_t drawCommands{}, targetPrepares{}, targetBinds{}, psoSelects{}, psoBinds{};
    bool measured{};
};

inline thread_local Work current;
inline thread_local bool active = false;
using Clock = std::chrono::steady_clock;

inline std::int64_t Elapsed(Clock::time_point start)
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
}

inline void Begin()
{
    current = {};
    active = true;
}

inline Work End()
{
    current.measured = active;
    active = false;
    return current;
}

template<class Create>
auto Graphics(Create create)
{
    if (!active) return create();
    const auto start = Clock::now();
    const auto result = create();
    const auto elapsed = Elapsed(start);
    ++current.creates;
    current.createNs += elapsed;
    if (elapsed > current.maxCreateNs) current.maxCreateNs = elapsed;
    return result;
}

template<class Job>
void Wait(Job& job)
{
    if (!active) { job.wait(); return; }
    const auto start = Clock::now();
    job.wait();
    ++current.waits;
    current.waitNs += Elapsed(start);
}

class Recording
{
    Queue* queue = nullptr;
    Clock::time_point start;
public:
    template<class Sort>
    Recording(bool isStatic, std::size_t packets, Sort sort)
    {
        if (!active) { sort(); return; }
        queue = isStatic ? &current.statics : &current.dynamics;
        queue->packets += static_cast<std::int64_t>(packets);
        const auto before = Clock::now();
        sort();
        queue->sortNs += Elapsed(before);
        start = Clock::now();
    }
    Recording(const Recording&) = delete;
    Recording& operator=(const Recording&) = delete;
    ~Recording() { if (queue) queue->recordNs += Elapsed(start); }
};
}
