#pragma once
#include "../../../xrCoop/coop_guarded_call.h"
#include <atomic>
#include <memory>
#include <vector>

namespace dx12::scene
{
// Ready publishes the image fields, including a completed load with a missing image.
// A fresh request may publish its immutable material description before the image.
class TextureLoadState
{
    enum class State : unsigned char { idle, pending, pendingPreloaded, ready };
    mutable SRWLOCK lock = SRWLOCK_INIT;
    mutable CONDITION_VARIABLE changed = CONDITION_VARIABLE_INIT;
    DWORD worker{};
    std::atomic<State> state{State::idle};

    void Finish(State next)
    {
        AcquireSRWLockExclusive(&lock);
        worker = 0;
        state.store(next, std::memory_order_release);
        WakeAllConditionVariable(&changed);
        ReleaseSRWLockExclusive(&lock);
    }

    // The loader may query its own texture. A queued request without a worker
    // must still block image readers, even if its material is already known.
    bool WaitLocked(bool metadataOnly) const
    {
        bool waited = false;
        while (Pending() && !(metadataOnly && Preloaded()) && worker != GetCurrentThreadId())
        {
            waited = true;
            SleepConditionVariableSRW(&changed, &lock, INFINITE, CONDITION_VARIABLE_LOCKMODE_SHARED);
        }
        return waited;
    }

public:
    bool Ready() const { return state.load(std::memory_order_acquire) == State::ready; }
    bool Pending() const
    {
        const auto value = state.load(std::memory_order_acquire);
        return value == State::pending || value == State::pendingPreloaded;
    }

    bool Preloaded() const { return state.load(std::memory_order_acquire) == State::pendingPreloaded; }

    enum class MetadataRead { available, early, waited };

    // Finish and Run both take this lock exclusively. A cancellation or a
    // subsequent worker therefore cannot race the copy, even after a wakeup.
    template<class T> MetadataRead CopyMetadata(const T& source, T& result) const
    {
        AcquireSRWLockShared(&lock);
        const bool waited = WaitLocked(true);
        const bool early = Preloaded();
        result = source;
        ReleaseSRWLockShared(&lock);
        if (waited) return MetadataRead::waited;
        return early ? MetadataRead::early : MetadataRead::available;
    }

    bool Reserve(bool preloaded = false)
    {
        State idle = State::idle;
        const State next = preloaded ? State::pendingPreloaded : State::pending;
        return state.compare_exchange_strong(idle, next, std::memory_order_acq_rel);
    }

    void Cancel() { Finish(State::idle); }

    // Called by the owner after unloading, once the texture fields are clear.
    void Reset() { state.store(State::idle, std::memory_order_release); }

    template<class F> void Run(F guardedLoad)
    {
        AcquireSRWLockExclusive(&lock);
        worker = GetCurrentThreadId();
        ReleaseSRWLockExclusive(&lock);
        guardedLoad();
        Finish(State::ready);
    }

    void Wait() const
    {
        if (!Pending()) return;
        AcquireSRWLockShared(&lock);
        WaitLocked(false);
        ReleaseSRWLockShared(&lock);
    }
};

// Registry access serializes Queue and Collect. Keep the last intrusive reference
// on the manager side so worker completion cannot erase a registry entry.
template<class Ref> class TextureLoads
{
    // Only the submitted callable keeps this reservation after Queue returns.
    // Dropping a canceled callable must wake readers even if its body never ran.
    struct Request
    {
        explicit Request(const std::shared_ptr<Ref>& owner) : pin(owner) {}
        std::shared_ptr<Ref> pin;
        std::atomic<bool> reserved{false};

        void Cancel()
        {
            if (reserved.exchange(false)) (*pin)->load.Cancel();
        }
        ~Request() { Cancel(); }

        void Run()
        {
            if (reserved.exchange(false))
                (*pin)->load.Run([this] { (*pin)->LoadTask(); });
        }
    };

public:
    template<class Tasks> bool Queue(Tasks& tasks, const Ref& owner, char* why, size_t capacity, bool preloaded = false)
    {
        if (owner->load.Ready() || owner->load.Pending()) return true;
        auto pin = std::make_shared<Ref>(owner);
        auto request = std::make_shared<Request>(pin);
        pending.push_back(pin);
        if (!owner->load.Reserve(preloaded))
        {
            // No worker received this pin. The caller still holds owner.
            pending.pop_back();
            return true;
        }
        request->reserved = true;

        // This caller builds without C++ unwinding. Explicitly release the
        // reservation on submission failure, outside the guarded call.
        auto submit = [&tasks, run = [request] { request->Run(); }] { tasks.run(run); };
        if (coop::guard::call([](void* p) { (*static_cast<decltype(submit)*>(p))(); }, &submit, why, capacity))
            return true;
        request->Cancel();
        return false;
    }

    // Transfer completed pins to the caller for release after unlocking the registry.
    std::vector<std::shared_ptr<Ref>> Collect()
    {
        std::vector<std::shared_ptr<Ref>> completed;
        for (size_t i = 0; i < pending.size();)
        {
            if (pending[i].use_count() != 1)
            {
                ++i;
                continue;
            }
            completed.push_back(std::move(pending[i]));
            if (i + 1 != pending.size()) pending[i] = std::move(pending.back());
            pending.pop_back();
        }
        return completed;
    }

private:
    std::vector<std::shared_ptr<Ref>> pending;
};
}
