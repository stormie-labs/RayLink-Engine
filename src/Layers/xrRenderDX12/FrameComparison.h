#pragma once
#include "ComparisonSwitch.h"
#include <algorithm>
#include <memory>
#include <new>

namespace dx12::compare
{
// Only commands touch the mailbox from outside the frame owner. A cancellation
// takes effect after outstanding work joins, never halfway through a draw.
constexpr unsigned StopBit = 1u << 31;
inline std::atomic<unsigned> mailbox{0};
inline bool Busy() { return mailbox.load() != 0; }
inline bool Cancelled() { return (mailbox.load() & StopBit) != 0; }
inline bool Request(Feature feature)
{
    unsigned idle = 0;
    return mailbox.compare_exchange_strong(idle, unsigned(feature));
}
inline void Cancel()
{
    auto current = mailbox.load();
    while (current && !mailbox.compare_exchange_weak(current, current | StopBit)) {}
}

enum class Event { Continue, Switch, Complete, Invalid };
struct Result
{
    bool normal;
    unsigned frames;
    double fps, low;
    double ms[4];
    unsigned over[4];
};

struct Difference
{
    double median, least, greatest;
    unsigned improved;
};

inline Result Summarize(double* seconds, unsigned count, double elapsed, bool normal)
{
    const unsigned slow = (count + 99) / 100;
    std::sort(seconds, seconds + count);
    double tail = 0;
    for (unsigned i = count - slow; i < count; ++i) tail += seconds[i];
    Result row = {normal, count, count / elapsed, slow / tail, {}, {}};
    // Nearest rank. Count strict threshold crossings in the same sorted sample.
    constexpr unsigned perThousand[] = {500, 950, 990, 999};
    constexpr double limits[] = {0.0167, 0.025, 0.0333, 0.050};
    for (unsigned i = 0; i < 4; ++i)
    {
        row.ms[i] = seconds[(count * perThousand[i] - 1) / 1000] * 1000.;
        row.over[i] = unsigned(seconds + count - std::upper_bound(seconds, seconds + count, limits[i]));
    }
    return row;
}

struct Run
{
    static constexpr unsigned phases = 12;
    static constexpr unsigned capacity = 32768;
    unsigned feature, phase = 0, count = 0, settled = 0;
    unsigned long long first = 0, start = 0, last = 0;
    double seconds[capacity];
    bool anchor = false, measuring = false;
    Result results[phases]{}, whole[phases]{};

    explicit Run(unsigned which) : feature(which) { Select(); }
    bool Normal() const { return ((phase / 2 + phase) & 1) != 0; }
    void Select() const { disabled.store(Normal() || feature == Noise ? 0u : feature); }

    // The game can keep simulating after focus moves to another window.
    // Keep capped or background runs comparable and label them explicitly.
    int cap = -1;
    bool focused = false, pacingChanged = false;

    void RecordPacing(bool foreground, int limit)
    {
        if (cap < 0)
        {
            cap = limit;
            focused = foreground;
        }
        else if (focused != foreground || cap != limit)
            pacingChanged = true;
    }

    Event Sample(unsigned long long now, unsigned long long hz)
    {
        if (!hz) return Event::Invalid;
        if (!anchor)
        {
            anchor = true;
            first = start = last = now;
            return Event::Continue;
        }
        // Subtract QPC ticks before conversion so an exact threshold stays equal
        // regardless of machine uptime.
        if (now <= last) return Event::Invalid;
        const double dt = double(now - last) / double(hz);
        if (dt > 2.0) return Event::Invalid;
        last = now;
        if (count == capacity) return Event::Invalid;
        seconds[count++] = dt;
        if (!measuring)
        {
            if (double(now - start) / double(hz) >= 2.0)
            {
                settled = count;
                measuring = true;
                start = now;
            }
            return Event::Continue;
        }
        const double elapsed = double(now - start) / double(hz);
        if (elapsed < 10.0) return Event::Continue;
        if (count - settled < 100) return Event::Invalid;

        results[phase] = Summarize(seconds + settled, count - settled, elapsed, Normal());
        whole[phase] = Summarize(seconds, count, double(now - first) / double(hz), Normal());
        if (++phase == phases) return Event::Complete;
        count = settled = 0;
        measuring = anchor = false;
        Select();
        return Event::Switch;
    }

    Difference Delta(bool low) const
    {
        double deltas[phases / 2];
        for (unsigned i = 0; i < phases; i += 2)
        {
            const auto& a = results[i + unsigned(results[i].normal)];
            const auto& b = results[i + unsigned(!results[i].normal)];
            deltas[i / 2] = low ? b.low - a.low : b.fps - a.fps;
        }
        std::sort(deltas, deltas + phases / 2);
        constexpr unsigned pairs = phases / 2;
        const double median = (deltas[(pairs - 1) / 2] + deltas[pairs / 2]) * 0.5;
        const auto firstWin = std::upper_bound(deltas, deltas + pairs, 0.);
        return {median, deltas[0], deltas[pairs - 1], unsigned(deltas + pairs - firstWin)};
    }
};

inline std::unique_ptr<Run> run;
// Present and frame boundaries share the render owner.
inline unsigned long long presented = 0;
inline unsigned outputs = 0;
inline bool Start()
{
    const unsigned feature = mailbox.load();
    if (!feature || (feature & StopBit) || run) return false;
    run.reset(new (std::nothrow) Run(feature));
    return !!run;
}
inline void Reset()
{
    watching.store(0);
    observed.store(false);
    disabled.store(0);
    run.reset();
    mailbox.store(0);
}
}
