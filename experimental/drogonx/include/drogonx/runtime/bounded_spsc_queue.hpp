#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace drogonx::runtime
{
// Fixed-capacity SPSC queue. Exactly one producer and one consumer are permitted.
template <typename T, std::size_t Capacity>
class BoundedSpscQueue
{
    static_assert(Capacity > 0, "Capacity must be non-zero");
    static_assert((Capacity & (Capacity - 1)) == 0, "Capacity must be a power of two");
    static_assert(Capacity < (std::uint64_t{1} << 63), "Capacity is too large");
    static_assert(std::is_trivially_copyable_v<T>, "T must be trivially copyable");
  public:
    BoundedSpscQueue() = default;
    BoundedSpscQueue(const BoundedSpscQueue &) = delete;
    BoundedSpscQueue &operator=(const BoundedSpscQueue &) = delete;

    [[nodiscard]] bool try_push(const T &value) noexcept
    {
        const std::uint64_t head = head_.load(std::memory_order_relaxed);
        if (head - producer_cached_tail_ >= Capacity)
        {
            producer_cached_tail_ = tail_.load(std::memory_order_acquire);
            if (head - producer_cached_tail_ >= Capacity)
                return false;
        }
        slots_[static_cast<std::size_t>(head) & mask] = value;
        head_.store(head + 1, std::memory_order_release);
        return true;
    }

    [[nodiscard]] bool try_pop(T &value) noexcept
    {
        const std::uint64_t tail = tail_.load(std::memory_order_relaxed);
        if (tail == consumer_cached_head_)
        {
            consumer_cached_head_ = head_.load(std::memory_order_acquire);
            if (tail == consumer_cached_head_)
                return false;
        }
        value = slots_[static_cast<std::size_t>(tail) & mask];
        tail_.store(tail + 1, std::memory_order_release);
        return true;
    }

    [[nodiscard]] static constexpr std::size_t capacity() noexcept { return Capacity; }
  private:
    static constexpr std::size_t mask = Capacity - 1;
    alignas(64) std::atomic<std::uint64_t> head_{0};
    alignas(64) std::atomic<std::uint64_t> tail_{0};
    alignas(64) std::uint64_t producer_cached_tail_{0};
    alignas(64) std::uint64_t consumer_cached_head_{0};
    alignas(64) std::array<T, Capacity> slots_{};
};
} // namespace drogonx::runtime
