#pragma once
#include <algorithm>

namespace dx12
{
constexpr unsigned TreeShadowLimit = 16;

// Match the three rows written by the ordinary matrix constant setter.
template<class Row, class Matrix>
void TreeRows(Row* out, const Matrix& m)
{
    out[0].set(m._11, m._21, m._31, m._41);
    out[1].set(m._12, m._22, m._32, m._42);
    out[2].set(m._13, m._23, m._33, m._43);
}

// Only the opaque sun depth pass may reorder this disposable range. The
// packed sort key loses pointer bits, so it cannot establish compatibility.
template<class Packet, class IsTree, class Mesh, class Draw>
Packet* GroupTreeShadows(Packet* first, Packet* end, IsTree tree, Mesh mesh, Draw draw)
{
    auto* stop = first + 1;
    while (stop != end && tree(*stop) &&
        stop->pState == first->pState && stop->pVS == first->pVS && stop->pPS == first->pPS &&
        stop->pGS == first->pGS && stop->pHS == first->pHS && stop->pDS == first->pDS &&
        stop->pCS == first->pCS && stop->pTextures == first->pTextures)
        ++stop;
    if (stop == first + 1)
    {
        draw(first, 1);
        return stop;
    }
    std::sort(first, stop, [&](const Packet& a, const Packet& b) { return mesh(a) < mesh(b); });
    while (first != stop)
    {
        const auto key = mesh(*first);
        unsigned count = 1;
        while (count < TreeShadowLimit && first + count != stop && mesh(first[count]) == key)
            ++count;
        draw(first, count);
        first += count;
    }
    return stop;
}
}
