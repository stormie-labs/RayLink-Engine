#pragma once
#include <algorithm>

namespace R_dsgraph
{
inline constexpr u32 ParallelPacketCount = 4096;

inline void SortPackets(RenderQueue& queue)
{
    if (queue.size() < ParallelPacketCount)
        std::sort(queue.begin(), queue.end());
    else
        xr_parallel_sort(queue.begin(), queue.end());
}

// State belongs to one pass. Compact keys group packets but truncate pointer
// bits, so DX12 compares the actual bindings and clears stale nullable stages
// on the first packet. The legacy backend retains its high-key shortcut.
class PacketBindings
{
    vs_type vs = nullptr;
    ps_type ps = nullptr;
#if defined(USE_DX10) || defined(USE_DX11)
    gs_type gs = nullptr;
#endif
#ifdef USE_DX11
    hs_type hs = nullptr;
    ds_type ds = nullptr;
#endif
    R_constant_table* constants = nullptr;
    ID3DState* state = nullptr;
    STextureList* textures = nullptr;
#ifdef RAYLINK_DX12
    bool first = true;
#else
    static constexpr bool first = false;
    u64 high = 0;
#endif

    template<class T>
    static bool Changed(T& current, T next)
    {
        if (current == next) return false;
        current = next;
        return true;
    }

public:
    template<class Cache, class Renderer>
    void Apply(Cache& cache, Renderer& renderer, const RenderPacket& packet)
    {
#ifndef RAYLINK_DX12
        if (Changed(high, packet.sortKey.high))
#endif
        {
            if (Changed(state, packet.pState)) cache.set_States(state);
#if defined(USE_DX10) || defined(USE_DX11)
            if (Changed(gs, packet.pGS) || first) cache.set_GS(gs);
#endif
#ifdef USE_DX11
            if (Changed(hs, packet.pHS) || first) cache.set_HS(hs);
            if (Changed(ds, packet.pDS) || first) cache.set_DS(ds);
#endif
        }
        if (Changed(vs, packet.pVS)) cache.set_VS(vs);
        if (Changed(ps, packet.pPS) || first) cache.set_PS(ps);
        if (Changed(constants, packet.pCS) || first) cache.set_Constants(constants);
        if (Changed(textures, packet.pTextures))
        {
            cache.set_Textures(textures);
            renderer.apply_lmaterial();
        }
#ifdef RAYLINK_DX12
        first = false;
#endif
    }
};
}
