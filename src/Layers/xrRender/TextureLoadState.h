#pragma once

#include "../../xrCore/_thread_types.h"
#include "../../xrCore/xrSyncronize.h"

#include <condition_variable>
#include <functional>
#include <memory>

// One claim covers the time spent in the queue as well as the actual load.
// Resource writes are published before readers observe Loaded or stop waiting.
class TextureLoadState
{
    enum State : u32 { Unloaded, Queued, Loading, Loaded, Unloading };
    xr_atomic_u32 state{State::Unloaded};
    mutable xrSRWLock mutex;
    mutable std::condition_variable_any changed;
    u64 queue_id = 0;

    // The caller holds an exclusive xrSRWLockGuard. The condition variable
    // releases that lock while sleeping and reacquires it before returning;
    // the adapter does not take a second, recursive SRW acquisition.
    template <typename Predicate>
    void wait_locked(Predicate ready) const
    {
        struct WaitLock
        {
            xrSRWLock& mutex;
            void lock() { mutex.AcquireExclusive(); }
            void unlock() { mutex.ReleaseExclusive(); }
        } lock{mutex};
        changed.wait(lock, ready);
    }

    void cancel_queue(u64 id)
    {
        xrSRWLockGuard lock(mutex);
        if (queue_id == id && state.load(std::memory_order_relaxed) == State::Queued)
        {
            state.store(State::Unloaded, std::memory_order_release);
            changed.notify_all();
        }
    }

    void finish(State result)
    {
        {
            xrSRWLockGuard lock(mutex);
            state.store(result, std::memory_order_release);
        }
        changed.notify_all();
    }

    struct Completion
    {
        TextureLoadState& owner;
        State result = State::Unloaded;
        ~Completion() { owner.finish(result); }
    };

    template <typename Owner>
    struct QueuedLoad
    {
        Owner owner;
        TextureLoadState& state;
        u64 id;
        QueuedLoad(Owner owner, TextureLoadState& state, u64 id)
            : owner(owner), state(state), id(id) {}
        // Cancel before releasing the owning reference, including when PPL
        // discards the callback without running it.
        ~QueuedLoad() { state.cancel_queue(id); }

        template <typename Load>
        void load(Load operation) { state.load(operation, id); }
    };

public:
    bool loaded() const { return state.load(std::memory_order_acquire) == State::Loaded; }
    template <typename Operation>
    bool with_loaded(Operation operation)
    {
        if (!loaded()) return false;
        xrSRWLockGuard lock(mutex);
        if (state.load(std::memory_order_relaxed) != State::Loaded) return false;
        // Keep resource access serialized with the start of an unload. The
        // operation must not acquire this state lock again.
        operation();
        return true;
    }

    template <typename Unload>
    bool try_unload(Unload operation)
    {
        if (!loaded()) return false;
        {
            xrSRWLockGuard lock(mutex);
            if (state.load(std::memory_order_relaxed) != State::Loaded) return false;
            state.store(State::Unloading, std::memory_order_release);
        }
        Completion completion{*this};
        operation();
        return true;
    }

    template <typename Operation>
    bool with_loaded_pair(TextureLoadState& other, Operation operation)
    {
        if (this == &other) return with_loaded(operation);
        if (!loaded() || !other.loaded()) return false;
        // All paired acquisitions use the same order; SRW locks are not recursive.
        const bool first = std::less<const TextureLoadState*>{}(this, &other);
        xrSRWLockGuard first_lock(first ? mutex : other.mutex);
        xrSRWLockGuard second_lock(first ? other.mutex : mutex);
        if (!loaded() || !other.loaded()) return false;
        operation();
        return true;
    }

    bool busy() const
    {
        const u32 value = state.load(std::memory_order_acquire);
        return value == State::Queued || value == State::Loading || value == State::Unloading;
    }

    void wait() const
    {
        if (!busy()) return;
        xrSRWLockGuard lock(mutex);
        wait_locked([this]() { return !busy(); });
    }

    template <typename Owner, typename Submit>
    bool queue(Owner owner, Submit submit)
    {
        // Destroy the request after unlocking, even if submission throws.
        std::shared_ptr<QueuedLoad<Owner>> request;
        xrSRWLockGuard lock(mutex);
        if (state.load(std::memory_order_relaxed) != State::Unloaded) return false;
        request = std::make_shared<QueuedLoad<Owner>>(owner, *this, ++queue_id);
        state.store(State::Queued, std::memory_order_release);
        submit(request);
        return true;
    }

    template <typename Load>
    void load(Load operation, u64 id = 0)
    {
        {
            xrSRWLockGuard lock(mutex);
            if (id != 0)
            {
                if (queue_id != id || state.load(std::memory_order_relaxed) != State::Queued) return;
            }
            else
            {
                wait_locked([this]()
                {
                    const u32 value = state.load(std::memory_order_relaxed);
                    return value != State::Loading && value != State::Unloading;
                });
                if (state.load(std::memory_order_relaxed) == State::Loaded) return;
            }
            // A synchronous caller can service a queued load instead of waiting
            // for another PPL worker. The queued callback will then do nothing.
            state.store(State::Loading, std::memory_order_release);
        }
        Completion completion{*this};
        operation();
        completion.result = State::Loaded;
    }

    template <typename Publish>
    void publish(Publish operation)
    {
        {
            xrSRWLockGuard lock(mutex);
            wait_locked([this]()
            {
                const u32 value = state.load(std::memory_order_relaxed);
                return value != State::Loading && value != State::Unloading;
            });
            // A producer already owns the resource. Supersede a queued
            // placeholder load without waiting for its worker to be dispatched.
            state.store(State::Loading, std::memory_order_release);
        }
        Completion completion{*this};
        operation();
        completion.result = State::Loaded;
    }

    template <typename Unload>
    void unload(Unload operation)
    {
        {
            xrSRWLockGuard lock(mutex);
            wait_locked([this]()
            {
                const u32 value = state.load(std::memory_order_relaxed);
                return value != State::Loading && value != State::Unloading;
            });
            if (state.load(std::memory_order_relaxed) != State::Loaded)
            {
                // Cancel a queued load. The request keeps the texture alive,
                // and its ticket cannot service a later load request.
                state.store(State::Unloaded, std::memory_order_release);
                changed.notify_all();
                return;
            }
            state.store(State::Unloading, std::memory_order_release);
        }
        Completion completion{*this};
        operation();
    }
};
