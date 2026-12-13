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
    Snapshot read() const
    {
        return current_.load();
    }
    Snapshot snapshot() const
    {
        return current_.load();
    }
    Snapshot load() const
    {
        return current_.load();
    }
    void store(Snapshot next)
    {
        current_.store(std::move(next));
        generation_.fetch_add(1, std::memory_order_relaxed);
    }
    void store(T value)
    {
        store(std::make_shared<const T>(std::move(value)));
    }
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
        }
    }
    uint64_t generation() const noexcept
    {
        return generation_.load(std::memory_order_relaxed);
    }

  private:
    std::atomic<Snapshot> current_{nullptr};
    std::atomic<uint64_t> generation_{0};
};

}
