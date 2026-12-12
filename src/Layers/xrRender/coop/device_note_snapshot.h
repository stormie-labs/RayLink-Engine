#pragma once

#include "../../../xrCore/gpu_device_lost.h"
#include <cstdint>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <memory>

namespace coop_render
{
// Keep the native device and its optional adapter together across shutdown and replacement.
// Only the renderer allocates. The crash path skips a busy publisher and never calls COM under the lock.
template<class Device, class Adapter>
class DeviceNoteSnapshot
{
    struct Pair
    {
        Microsoft::WRL::ComPtr<Device> device;
        Microsoft::WRL::ComPtr<Adapter> adapter;

        Pair(Device* source, Adapter* output) : device(source), adapter(output) {}
    };

    SRWLOCK lock = SRWLOCK_INIT;
    std::shared_ptr<const Pair> current;

    // Catch driver faults inside the lifetime of the reader's reference, even with /EHsc.
    static bool query(const Pair& pair, char* out, unsigned int size)
    {
        __try
        {
            const HRESULT reason = pair.device->GetDeviceRemovedReason();
            DXGI_QUERY_VIDEO_MEMORY_INFO memory = {};
            const bool available = pair.adapter && SUCCEEDED(pair.adapter->QueryVideoMemoryInfo(
                0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memory));
            xr_gpu::format_note(out, size, reason, available, memory.CurrentUsage, memory.Budget);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    static bool query_memory(const Pair& pair, uint64_t& used, uint64_t& budget)
    {
        __try
        {
            DXGI_QUERY_VIDEO_MEMORY_INFO memory = {};
            if (FAILED(pair.adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memory)))
                return false;
            used = memory.CurrentUsage;
            budget = memory.Budget;
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

public:
    DeviceNoteSnapshot() = default;
    DeviceNoteSnapshot(const DeviceNoteSnapshot&) = delete;
    DeviceNoteSnapshot& operator=(const DeviceNoteSnapshot&) = delete;

    void set(Device* device, Adapter* adapter)
    {
        std::shared_ptr<const Pair> next;
        if (device)
            next = std::make_shared<Pair>(device, adapter);
        AcquireSRWLockExclusive(&lock);
        current.swap(next);
        ReleaseSRWLockExclusive(&lock);
        // The displaced pair releases its COM references outside the lock, after its last reader.
    }

    bool read(char* out, unsigned int size)
    {
        if (!TryAcquireSRWLockShared(&lock))
            return false;
        const auto snapshot = current;
        ReleaseSRWLockShared(&lock);
        return snapshot && query(*snapshot, out, size);
    }

    // The adapter's local video memory in use and the budget the system gives the process, bytes; false: not known.
    bool memory(uint64_t& used, uint64_t& budget)
    {
        if (!TryAcquireSRWLockShared(&lock))
            return false;
        const auto snapshot = current;
        ReleaseSRWLockShared(&lock);
        return snapshot && snapshot->adapter && query_memory(*snapshot, used, budget);
    }
};
}
