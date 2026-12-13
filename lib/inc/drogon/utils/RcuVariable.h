#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <utility>

#if !defined(__cpp_lib_atomic_shared_ptr) || \
    __cpp_lib_atomic_shared_ptr < 201711L
#error "drogon::RcuVariable requires C++20 std::atomic<std::shared_ptr<...>>"
#endif

namespace drogon
{

// RcuVariable<T> publishes immutable snapshots of T for lock-free reads.
//
// Honest naming note: this is not a textbook RCU epoch scheme with explicit
// grace periods. It is an RCU-style design built on
// std::atomic<std::shared_ptr<const T>> snapshots (sometimes called
// QSBR-lite):
//
// - Writers publish a brand new shared_ptr<const T> with store(); the
//   previously published object is never mutated through this class.
// - Readers call read() (or snapshot()) and receive their own copy of the
//   shared_ptr. The copy keeps the snapshot alive for exactly as long as
//   the reader uses it, so reclamation is automatic via the reference
//   count when the last reader copy and the published copy are gone.
// - There is no reader-side mutex, no retired-pointer list, and no epoch
//   counter to drain. The cost of a read is one atomic shared_ptr load,
//   which performs a reference count increment and later a decrement.
// - Writers serialize publication among themselves only through the atomic
//   store (or the compare_exchange loop in update()); concurrent store()
//   calls are data-race free, and the last store to take effect wins.
//
// T must be treated as immutable after publication. If T is mutable by
// nature, publish a fresh copy on every change (see update()).
//
// Requires C++20 std::atomic<std::shared_ptr<...>>, the same requirement
// as drogon::DynamicConfig.
template <typename T>
class RcuVariable
{
  public:
    using Snapshot = std::shared_ptr<const T>;

    RcuVariable() = default;

    explicit RcuVariable(Snapshot initial)
        : current_(std::move(initial))
    {
    }

    explicit RcuVariable(T value)
        : current_(std::make_shared<const T>(std::move(value)))
    {
    }

    RcuVariable(const RcuVariable &) = delete;
    RcuVariable &operator=(const RcuVariable &) = delete;
    RcuVariable(RcuVariable &&) = delete;
    RcuVariable &operator=(RcuVariable &&) = delete;

    // Lock-free snapshot read. Returns an empty shared_ptr when nothing
    // has been published yet.
    Snapshot read() const
    {
        return current_.load();
    }

    // Alias for read(), matching the DynamicConfig naming.
    Snapshot snapshot() const
    {
        return current_.load();
    }

    // Alias for read().
    Snapshot load() const
    {
        return current_.load();
    }

    // Publishes a new snapshot, replacing the previously published one.
    // Snapshots already handed out by read() remain valid and unchanged.
    void store(Snapshot next)
    {
        current_.store(std::move(next));
        generation_.fetch_add(1, std::memory_order_relaxed);
    }

    // Publishes a snapshot constructed from value.
    void store(T value)
    {
        store(std::make_shared<const T>(std::move(value)));
    }

    // Atomic read-modify-write: fn receives the currently published
    // snapshot (possibly empty) and returns the next snapshot. The
    // compare_exchange loop retries with a fresh snapshot when a
    // concurrent writer wins the race. fn may therefore be called more
    // than once and must be free of externally visible side effects.
    // Returns the snapshot that was published.
    template <typename F>
    Snapshot update(F &&fn)
    {
        Snapshot desired = current_.load();
        while (true)
        {
            Snapshot next = fn(desired);
            if (current_.compare_exchange_weak(desired, next))
            {
                generation_.fetch_add(1, std::memory_order_relaxed);
                return next;
            }
            // desired was refreshed by compare_exchange_weak; retry.
        }
    }

    // Number of successful publications performed through this object.
    uint64_t generation() const noexcept
    {
        return generation_.load(std::memory_order_relaxed);
    }

  private:
    std::atomic<Snapshot> current_{nullptr};
    std::atomic<uint64_t> generation_{0};
};

}  // namespace drogon
