#pragma once
#include <cstddef>
#include <intrin.h>

namespace dx12
{
struct ConstantMasks
{
    unsigned vertex{}, pixel{}, geometry{}, hull{}, domain{}, compute{};
};

inline unsigned FirstConstantSlot(unsigned mask)
{
    unsigned long index;
    _BitScanForward(&index, mask);
    return index;
}

// The table owns these pointers until Apply updates the backend's owning slots.
// Multiple records for one slot retain the last entry, as in the legacy path.
template<class Buffer, std::size_t N>
struct StageConstants
{
    static_assert(N < 32);
    Buffer* values[N];
    unsigned mask = 0;

    void Set(unsigned index, Buffer* buffer)
    {
        if (index >= N) return;
        values[index] = buffer;
        if (buffer) mask |= 1u << index;
        else mask &= ~(1u << index);
    }

    template<class Slot, class Context, class Setter>
    void Apply(Slot (&slots)[N], unsigned& active, Context* context, Setter set) const
    {
        unsigned first = N, last = 0;
        for (unsigned bits = active | mask; bits; bits &= bits - 1)
        {
            const unsigned i = FirstConstantSlot(bits);
            auto* next = (mask & (1u << i)) ? values[i] : nullptr;
            if (slots[i]._get() == next) continue;
            slots[i]._set(next);
            if (first == N) first = i;
            last = i;
        }
        active = mask;
        if (first == N) return;

        // Preserve table-switch clears, including holes inside the changed range.
        decltype(values[0]->GetBuffer()) buffers[N];
        for (unsigned i = first; i <= last; ++i)
            buffers[i] = slots[i] ? slots[i]->GetBuffer() : nullptr;
        (context->*set)(first, last - first + 1, buffers + first);
    }
};

// Restore only occupied slots after direct effects. Context owns the authoritative
// bindings and MaterialBindings resolves their current upload at draw time.
template<class Slot, std::size_t N, class Context, class Setter>
void BindStage(Slot (&slots)[N], unsigned mask, Context* context, Setter set)
{
    decltype(slots[0]->GetBuffer()) buffers[N];
    while (mask)
    {
        const unsigned first = FirstConstantSlot(mask);
        unsigned i = first;
        do
        {
            slots[i]->Flush();
            buffers[i] = slots[i]->GetBuffer();
            mask &= mask - 1;
            ++i;
        } while (mask & (1u << i));
        (context->*set)(first, i - first, buffers + first);
    }
}

template<class Cache, class Context>
void BindAll(Cache& cache, Context* context)
{
    const auto& active = cache.constantMasks;
    BindStage(cache.m_aVertexConstants, active.vertex, context, &Context::VSSetConstantBuffers);
    BindStage(cache.m_aPixelConstants, active.pixel, context, &Context::PSSetConstantBuffers);
    BindStage(cache.m_aGeometryConstants, active.geometry, context, &Context::GSSetConstantBuffers);
    BindStage(cache.m_aHullConstants, active.hull, context, &Context::HSSetConstantBuffers);
    BindStage(cache.m_aDomainConstants, active.domain, context, &Context::DSSetConstantBuffers);
    BindStage(cache.m_aComputeConstants, active.compute, context, &Context::CSSetConstantBuffers);
}

template<class Context, class Table>
void BindCompute(Context* context, Table& table, unsigned slotMask)
{
    for (auto& entry : table)
    {
        entry.second->Flush();
        auto* buffer = entry.second->GetBuffer();
        context->CSSetConstantBuffers(entry.first & slotMask, 1, &buffer);
    }
}
}
