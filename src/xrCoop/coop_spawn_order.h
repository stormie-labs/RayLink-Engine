#pragma once

#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace coop::spawn_order
{
enum class Rank : uint8_t { other, child, root };

// Preserve arrival order within each class. An invalid rank leaves the entire queue intact.
template <class Queue, class Priority>
void sort(Queue& queue, Priority priority)
{
    if (queue.size() < 2)
        return;

    constexpr size_t local_capacity = 64;
    Rank local[local_capacity];
    std::vector<Rank> overflow;
    Rank* keys = local;
    if (queue.size() > local_capacity)
    {
        overflow.resize(queue.size());
        keys = overflow.data();
    }

    bool ordered = true;
    bool valid = true;
    Rank previous = Rank::root;
    auto next = keys;
    for (const auto& event : queue)
    {
        const Rank key = priority(event);
        if (key > Rank::root)
            valid = false;
        if (key > previous)
            ordered = false;
        *next++ = previous = key;
    }
    if (!valid || ordered)
        return;

    // xalloc::construct can copy rvalues on insertion. Assign into empty slots instead.
    Queue sorted(queue.size());
    auto out = sorted.begin();
    for (Rank rank : {Rank::root, Rank::child, Rank::other})
    {
        auto key = keys;
        for (auto& event : queue)
            if (*key++ == rank)
                *out++ = std::move(event);
    }
    queue.swap(sorted);
}
}
