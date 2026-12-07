#pragma once
#include <d3d11_1.h>
#include <cstring>

namespace dx12
{
struct ConstantRange
{
    ID3D11Buffer* buffer = nullptr; // Borrowed only during this generation.
    UINT64 generation = 0;
    UINT first = 0;
    UINT count = 0;

    ConstantRange binding(ID3D11Buffer* fallback) const
    {
        if (buffer) return *this;
        ConstantRange whole{};
        whole.buffer = fallback;
        return whole;
    }

    bool current(UINT64 epoch) const { return generation == epoch; }

    bool append(UINT64 epoch, unsigned char* page, UINT capacity, UINT& used,
        const void* shadow, UINT bytes)
    {
        if (!bytes || bytes > 65536u) return false;
        const UINT stride = (bytes + 255u) & ~255u;
        if (used > capacity || stride > capacity - used) return false;
        std::memcpy(page + used, shadow, bytes);
        std::memset(page + used + bytes, 0, stride - bytes);
        generation = epoch;
        first = used / 16u;
        count = stride / 16u;
        used += stride;
        return true;
    }
};

UINT64 ConstantGeneration();
HRESULT UploadConstant(ConstantRange& range, const void* shadow, UINT bytes);

// S_OK means the current binding is ready. S_FALSE asks the caller to discard
// and refill its ordinary buffer, then clear dirty only after a successful copy.
inline HRESULT TryPrepareConstant(ConstantRange& range, const void* shadow, UINT bytes,
    bool& dirty, UINT64 epoch)
{
    if (!dirty && range.current(epoch)) return S_OK;
    if (epoch)
    {
        const HRESULT status = UploadConstant(range, shadow, bytes);
        if (FAILED(status)) return status;
        if (status == S_OK)
        {
            dirty = false;
            return S_OK;
        }
    }
    range = {};
    range.generation = ConstantGeneration();
    dirty = true;
    return S_FALSE;
}

// Set false for a one-call-per-slot comparison with identical upload semantics.
constexpr bool batchAdjacentConstants = true;

// Reassert active slots after direct context users. Never span a hole: it may
// belong to another pass. Whole buffers use the legacy API even on mixed pages.
template<bool Batch>
class StageBatch
{
public:
    template<class Slot, size_t N, class Context, class SetRanges, class SetWhole>
    void add(Slot (&slots)[N], UINT i, Context* context, SetRanges ranges, SetWhole whole)
    {
        static_assert(N <= limit);
        const auto submit = [&]()
        {
            if (!length) return;
            if (count[0])
                (context->*ranges)(start, length, buffers, first, count);
            else
                (context->*whole)(start, length, buffers);
            length = 0;
        };
        if (!slots[i])
        {
            submit();
            return;
        }
        slots[i]->Flush();
        const auto binding = slots[i]->Binding();
        if (length && ((count[0] != 0) != (binding.count != 0))) submit();
        if (!length) start = i;
        buffers[length] = binding.buffer;
        first[length] = binding.first;
        count[length] = binding.count;
        ++length;
        if constexpr (!Batch) submit();
        else if (i + 1 == N) submit();
    }

private:
    static constexpr UINT limit = D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT;
    ID3D11Buffer* buffers[limit];
    UINT first[limit], count[limit];
    UINT start = 0, length = 0;
};

template<class Cache>
void BindAll(Cache& cache, ID3D11DeviceContext1* context)
{
    // Preserve slot-major upload order, including which snapshot reaches a full page.
    StageBatch<batchAdjacentConstants> vs, ps, gs, hs, ds, cs;
    for (UINT i = 0; i < Cache::MaxCBuffers; ++i)
    {
        vs.add(cache.m_aVertexConstants, i, context, &ID3D11DeviceContext1::VSSetConstantBuffers1, &ID3D11DeviceContext::VSSetConstantBuffers);
        ps.add(cache.m_aPixelConstants, i, context, &ID3D11DeviceContext1::PSSetConstantBuffers1, &ID3D11DeviceContext::PSSetConstantBuffers);
        gs.add(cache.m_aGeometryConstants, i, context, &ID3D11DeviceContext1::GSSetConstantBuffers1, &ID3D11DeviceContext::GSSetConstantBuffers);
        hs.add(cache.m_aHullConstants, i, context, &ID3D11DeviceContext1::HSSetConstantBuffers1, &ID3D11DeviceContext::HSSetConstantBuffers);
        ds.add(cache.m_aDomainConstants, i, context, &ID3D11DeviceContext1::DSSetConstantBuffers1, &ID3D11DeviceContext::DSSetConstantBuffers);
        cs.add(cache.m_aComputeConstants, i, context, &ID3D11DeviceContext1::CSSetConstantBuffers1, &ID3D11DeviceContext::CSSetConstantBuffers);
    }
}

template<class Table>
void BindCompute(ID3D11DeviceContext1* context, Table& table)
{
    // Handlers may have changed the shadow since the table was selected.
    for (UINT i = 0; i < table.size(); ++i)
    {
        auto& slot = table[i].second;
        slot->Flush();
        const auto binding = slot->Binding();
        if (binding.count)
            context->CSSetConstantBuffers1(i, 1, &binding.buffer, &binding.first, &binding.count);
        else
            context->CSSetConstantBuffers(i, 1, &binding.buffer);
    }
}

// The UI backend restores VS b0 through the legacy API, losing its subrange.
class ScopedVertexConstants
{
public:
    explicit ScopedVertexConstants(ID3D11DeviceContext1* context) : context_(context)
    {
        if (ConstantGeneration())
            context_->VSGetConstantBuffers1(0, 1, &previous_, &first_, &count_);
    }

    ~ScopedVertexConstants()
    {
        if (!previous_) return;
        context_->VSSetConstantBuffers1(0, 1, &previous_, &first_, &count_);
        previous_->Release();
    }

    ScopedVertexConstants(const ScopedVertexConstants&) = delete;
    ScopedVertexConstants& operator=(const ScopedVertexConstants&) = delete;

private:
    ID3D11DeviceContext1* context_;
    ID3D11Buffer* previous_ = nullptr;
    UINT first_ = 0, count_ = 0;
};

}
