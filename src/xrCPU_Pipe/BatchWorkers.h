#pragma once

#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <thread>

namespace skinning
{
// One producer fills the slots, executes the last one and joins before
// reusing the caller's arguments. Helpers sleep between batches.
class BatchWorkers
{
    struct Slot
    {
        BatchWorkers* owner;
        HANDLE thread;
        HANDLE ready;
        LPPTTAPI_WORKER_FUNC run;
        LPVOID argument;
    };

    Slot* slots = nullptr;
    DWORD assigned = 0;
    HANDLE completed = nullptr;
    LONG remaining = 0;

    static void signal(HANDLE event)
    {
        // A broken private handle could strand a waiter or release live data.
        if (!SetEvent(event)) std::abort();
    }

    static void wait(HANDLE handle)
    {
        if (WaitForSingleObject(handle, INFINITE) != WAIT_OBJECT_0) std::abort();
    }

    static DWORD WINAPI runHelper(LPVOID parameter)
    {
        Slot& slot = *static_cast<Slot*>(parameter);
        auto& pool = *slot.owner;
        for (;;)
        {
            wait(slot.ready);
            if (!slot.run) return 0;
            slot.run(slot.argument);
            // The last finisher publishes all helper writes through the event.
            if (InterlockedDecrement(&pool.remaining) == 0) signal(pool.completed);
        }
    }

    static DWORD capacity()
    {
        DWORD n = std::thread::hardware_concurrency();
        if (!n) n = 4;
        const char option[] = "-max-threads";
        if (const char* value = strstr(GetCommandLineA(), option))
        {
            unsigned limit;
            if (sscanf_s(value + strlen(option), "%u", &limit) == 1 && limit && limit < n)
                n = limit;
        }
        return n;
    }

    DWORD size = 0;

    bool start(DWORD count)
    {
        slots = static_cast<Slot*>(std::calloc(count, sizeof(Slot)));
        if (!slots) return false;
        size = count;
        if (count == 1) return true;
        completed = CreateEvent(nullptr, FALSE, FALSE, nullptr);
        if (!completed) return false;
        for (DWORD i = 0; i + 1 < count; ++i)
        {
            Slot& slot = slots[i];
            slot.owner = this;
            slot.ready = CreateEvent(nullptr, FALSE, FALSE, nullptr);
            if (!slot.ready) return false;
            slot.thread = CreateThread(nullptr, 0, runHelper, &slot, 0, nullptr);
            if (!slot.thread) return false;
        }
        return true;
    }

public:
    BatchWorkers() = default;
    BatchWorkers(const BatchWorkers&) = delete;
    BatchWorkers& operator=(const BatchWorkers&) = delete;

    DWORD workerCount() const { return size; }

    DWORD initialize()
    {
        if (!slots && !start(capacity())) stop();
        return size;
    }

    // Engine shutdown joins explicitly while worker code and the OS
    // synchronization primitives are still available.
    void stop()
    {
        const DWORD count = size;
        if (!slots) return;
        // Partial startup follows the same shutdown path. Join individually
        // so the number of helpers can exceed the Win32 multi-wait limit.
        for (DWORD i = 0; i + 1 < count; ++i)
        {
            Slot& slot = slots[i];
            if (!slot.thread) continue;
            slot.run = nullptr;
            signal(slot.ready);
        }
        for (DWORD i = 0; i + 1 < count; ++i)
        {
            Slot& slot = slots[i];
            if (slot.thread)
            {
                wait(slot.thread);
                CloseHandle(slot.thread);
            }
            if (slot.ready) CloseHandle(slot.ready);
        }
        if (completed) CloseHandle(completed);
        std::free(slots);
        slots = nullptr;
        completed = nullptr;
        size = assigned = 0;
    }

    void add(LPPTTAPI_WORKER_FUNC function, LPVOID argument)
    {
        if (assigned == size || !function) std::abort();
        Slot& slot = slots[assigned++];
        slot.run = function;
        slot.argument = argument;
    }

    void run()
    {
        if (!assigned) return;
        const DWORD helpers = assigned - 1;
        if (helpers)
        {
            InterlockedExchange(&remaining, static_cast<LONG>(helpers));
            for (DWORD i = 0; i < helpers; ++i) signal(slots[i].ready);
        }
        Slot& caller = slots[helpers];
        caller.run(caller.argument);
        if (helpers) wait(completed);
        assigned = 0;
    }
};
}
