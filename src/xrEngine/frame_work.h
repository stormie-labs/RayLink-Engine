#pragma once
#include <cstdint>

namespace frame_measurements
{
// The server samples this work before sleeping to meet its frame rate.
// coop_mapserver_stats copies the accumulated values and starts a new window.
struct FrameWork
{
    std::uint32_t frames = 0;
    std::uint32_t total_ms = 0;
    std::uint32_t worst_ms = 0;

    void add(std::uint32_t ms)
    {
        ++frames;
        total_ms += ms;
        if (ms > worst_ms)
            worst_ms = ms;
    }
};
}
