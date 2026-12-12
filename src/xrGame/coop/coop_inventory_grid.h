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

// WidenGrid adds empty columns on the right. Cells are stored row by row, so each
// row moves to its new start, last row first, and every placed cell keeps its column and row.
template<class Cells>
void WidenGrid(Cells& cells, Ivector2& capacity, int width)
{
    if (width <= capacity.x)
        return;
    const int narrow = capacity.x;
    cells.resize(width * capacity.y);
    for (int y = capacity.y - 1; y >= 0; --y)
        for (int x = width - 1; x >= 0; --x)
            cells[y * width + x] = x < narrow ? cells[y * narrow + x] : typename Cells::value_type{};
    capacity.x = width;
}

// Grow appends one empty row without moving occupied cells. Only rectangles
// touching that row can become available. Compact can change the whole grid.
// Every item gets a place: a fixed list with no room after Compact, and an item
// taller or wider than the list, grow the list past its frame. The item stays
// visible and can be dragged out; the next ClearAll restores the list's size.
template<class Cells, class List, class Grow, class Widen>
Ivector2 PlaceGridItem(Cells& cells, const Ivector2& capacity, const Ivector2& size, List& list, Grow grow, Widen widen)
{
    Ivector2 pos{};
    if (FindGridSpace(cells, capacity, size, pos))
        return pos;

    const bool fixed = !list.IsAutoGrow();
    if (fixed)
    {
        list.Compact();
        if (FindGridSpace(cells, capacity, size, pos))
            return pos;
    }
    if (fixed || size.x > capacity.x)
    {
        static u32 overflows = 0;
        if (++overflows <= 16)
            ::Msg("! [coop] an inventory list of %dx%d cells has no room for an item of %dx%d: the list grows past its frame",
                capacity.x, capacity.y, size.x, size.y);
    }
    if (size.x > capacity.x)
    {
        widen(size.x);
        if (FindGridSpace(cells, capacity, size, pos))
            return pos;
    }
    for (;;)
    {
        grow();
        const int row = capacity.y - size.y;
        if (row >= 0 && FindGridSpace(cells, capacity, size, pos, row))
            return pos;
    }
}
}
