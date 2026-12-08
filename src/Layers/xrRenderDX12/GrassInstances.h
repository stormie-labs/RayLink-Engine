#pragma once

#include <cstring>
#include <xmmintrin.h>

namespace dx12
{
// The render owner has finished traversal before this pass starts. Never
// carry a sector result to the next pass, light or camera.
template<class Graph, class Sector, class Light>
inline bool GrassVisible(Graph& world, Sector outdoor, bool shadow, Light* light)
{
    return world.is_sector_visible(outdoor) &&
        (!shadow || !light || light->GMLight.is_sector_visible(outdoor));
}

template<class Item, class Row>
inline void PackGrass(const Item& item, float scale, Row* rows, Row* extra)
{
    // Both the slot pool and reflected constants can be unaligned. Copying
    // object bytes also avoids aliasing the engine matrix as a SIMD type.
    static_assert(sizeof(item.mRotY_calculated) == 4 * sizeof(__m128));
    static_assert(sizeof(Row) == sizeof(__m128));
    __m128 m[4];
    std::memcpy(m, &item.mRotY_calculated, sizeof(m));
    const __m128 k = _mm_set1_ps(scale);
    m[0] = _mm_mul_ps(m[0], k);
    m[1] = _mm_mul_ps(m[1], k);
    m[2] = _mm_mul_ps(m[2], k);
    _MM_TRANSPOSE4_PS(m[0], m[1], m[2], m[3]);
    std::memcpy(rows, m, 3 * sizeof(Row));
    rows[3].set(item.c_sun, item.c_sun, item.c_sun, item.c_hemi);
    if (extra)
        extra->set(item.normal.x, item.normal.y, item.normal.z, item.alpha);
}
}
