#pragma once
#include <atomic>

namespace dx12::compare
{
enum Feature : unsigned { Draw = 1, Images = 2, Canopy = 4, Direct = 8, Queue = 16, Noise = 32 };
inline std::atomic<unsigned> disabled{0};

inline std::atomic<unsigned> watching{0};
inline std::atomic<bool> observed{false};

inline void Observe(Feature feature) noexcept
{
    if (watching.load(std::memory_order_relaxed) == unsigned(feature) &&
        !observed.load(std::memory_order_relaxed))
        observed.store(true, std::memory_order_relaxed);
}

inline bool Disabled(Feature feature) noexcept
{
    return (disabled.load(std::memory_order_relaxed) & feature) != 0;
}
}
