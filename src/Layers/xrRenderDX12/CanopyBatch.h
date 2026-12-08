#pragma once

namespace dx12
{
constexpr unsigned CanopyLimit = 8;
constexpr unsigned CanopyRows = 9;

// The colour pass can observe primitive order, even for opaque leaves.
// Consume only an unbroken run with identical geometry and full bindings.
template<class Packet, class Tree, class Mesh>
unsigned CanopyRun(const Packet* first, const Packet* end, Tree tree, Mesh mesh)
{
    if (first == end || !tree(*first) || first->pGS || first->pHS || first->pDS)
        return 0;
    const auto key = mesh(*first);
    unsigned n = 1;
    while (n < CanopyLimit && first + n != end)
    {
        const auto& p = first[n];
        if (p.pState != first->pState || p.pVS != first->pVS || p.pPS != first->pPS ||
            p.pGS || p.pHS || p.pDS || p.pCS != first->pCS || p.pTextures != first->pTextures ||
            !tree(p) || mesh(p) != key)
            break;
        ++n;
    }
    return n;
}
}
