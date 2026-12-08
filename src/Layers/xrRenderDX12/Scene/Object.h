#pragma once
#include <d3d12.h>
#include <atomic>
#include <wrl/client.h>

namespace dx12::scene
{
// R4 shares material and resource references between its loader and render thread.
// Command submission retains the underlying GPU allocations separately.
class Object
{
public:
    ULONG AddRef() noexcept { return refs.fetch_add(1, std::memory_order_relaxed) + 1; }
    ULONG Release() noexcept
    {
        const ULONG left = refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (!left) delete this;
        return left;
    }
    virtual HRESULT SetPrivateData(REFGUID, UINT, const void*) { return DXGI_ERROR_UNSUPPORTED; }

protected:
    Object() = default;
    virtual ~Object() = default;

private:
    std::atomic<ULONG> refs{1};
};
}
