#pragma once

namespace coop
{
// SetCellsCapacity stores the grid in row order. Read live occupancy on every
// search because callers can retain mutable references to individual cells.
template<class Cells>
bool FindGridSpace(Cells& cells, const Ivector2& capacity, const Ivector2& size, Ivector2& pos, int firstRow = 0)
{
    if (size.x > capacity.x || size.y > capacity.y)
        return false;
    if (size.x <= 0 || size.y <= 0)
    {
        pos.x = pos.y = 0;
        return true;
    }

    if (size.x == 1 && size.y == 1)
    {
        for (auto it = cells.begin() + firstRow * capacity.x; it != cells.end(); ++it)
        {
            if (it->Empty())
            {
                const int index = static_cast<int>(it - cells.begin());
                pos.x = index % capacity.x;
                pos.y = index / capacity.x;
                return true;
            }
        }
        return false;
    }

    // Adjacent candidates share columns. A blocked column ends the run of
    // usable columns for this row, so no overlapping rectangle needs a rescan.
    for (int y = firstRow; y <= capacity.y - size.y; ++y)
    {
        int clear = 0;
        for (int x = 0; x < capacity.x; ++x)
        {
            ++clear;
            for (int dy = 0; dy < size.y; ++dy)
            {
                if (cells[(y + dy) * capacity.x + x].Empty()) continue;
                clear = 0;
                break;
            }
            if (clear == size.x)
            {
                pos.x = x + 1 - size.x;
                pos.y = y;
                return true;
            }
        }
    }
    return false;
}

// Grow appends one empty row without moving occupied cells. Only rectangles
// touching that row can become available. Compact can change the whole grid.
template<class Cells, class List, class Grow>
Ivector2 PlaceGridItem(Cells& cells, const Ivector2& capacity, const Ivector2& size, List& list, Grow grow)
{
    Ivector2 pos{};
    if (FindGridSpace(cells, capacity, size, pos))
        return pos;

    if (!list.IsAutoGrow())
    {
        list.Compact();
        if (FindGridSpace(cells, capacity, size, pos))
            return pos;
    }
    else if (size.x <= capacity.x)
    {
        for (;;)
        {
            grow();
            const int row = capacity.y - size.y;
            if (row >= 0 && FindGridSpace(cells, capacity, size, pos, row))
                return pos;
        }
    }

    R_ASSERT2(0, "there are no free room to place item");
    return pos;
}
}
