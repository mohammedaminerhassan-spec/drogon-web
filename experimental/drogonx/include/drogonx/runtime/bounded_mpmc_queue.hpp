#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace drogonx::runtime {

// Bounded lock-free MPMC queue based on per-slot sequence numbers.
// Capacity is fixed at construction and must be a power of two. try_push and
// try_pop never allocate, block, or acquire a mutex. They can fail spuriously
// under contention; callers should retry or apply explicit backpressure.
template <typename T, std::size_t Capacity>
class BoundedMpmcQueue final {
    static_assert(Capacity >= 2, "MPMC queue capacity must be at least two");
    static_assert((Capacity & (Capacity - 1)) == 0,
                  "MPMC queue capacity must be a power of two");
    static_assert(Capacity < (std::uint64_t{1} << 63),
                  "MPMC queue capacity is too large");
    static_assert(std::is_trivially_copyable_v<T>,
                  "MPMC queue values must be trivially copyable");

    struct alignas(64) Cell {
        std::atomic<std::size_t> sequence{0};
        T value{};
    };

public:
    BoundedMpmcQueue() noexcept {
        for (std::size_t i = 0; i < Capacity; ++i)
            cells_[i].sequence.store(i, std::memory_order_relaxed);
    }

    BoundedMpmcQueue(const BoundedMpmcQueue &) = delete;
    BoundedMpmcQueue &operator=(const BoundedMpmcQueue &) = delete;

    [[nodiscard]] bool try_push(const T &value) noexcept {
        Cell *cell = nullptr;
        std::size_t position = enqueue_position_.load(std::memory_order_relaxed);
        for (;;) {
            cell = &cells_[position & mask];
            const std::size_t sequence =
                cell->sequence.load(std::memory_order_acquire);
            const auto difference =
                static_cast<std::make_signed_t<std::size_t>>(sequence - position);
            if (difference == 0) {
                if (enqueue_position_.compare_exchange_weak(
                        position, position + 1,
                        std::memory_order_relaxed,
                        std::memory_order_relaxed))
                    break;
            } else if (difference < 0) {
                return false;
            } else {
                position = enqueue_position_.load(std::memory_order_relaxed);
            }
        }

        cell->value = value;
        cell->sequence.store(position + 1, std::memory_order_release);
        return true;
    }

    [[nodiscard]] bool try_pop(T &value) noexcept {
        Cell *cell = nullptr;
        std::size_t position = dequeue_position_.load(std::memory_order_relaxed);
        for (;;) {
            cell = &cells_[position & mask];
            const std::size_t sequence =
                cell->sequence.load(std::memory_order_acquire);
            const auto difference =
                static_cast<std::make_signed_t<std::size_t>>(
                    sequence - (position + 1));
            if (difference == 0) {
                if (dequeue_position_.compare_exchange_weak(
                        position, position + 1,
                        std::memory_order_relaxed,
                        std::memory_order_relaxed))
                    break;
            } else if (difference < 0) {
                return false;
            } else {
                position = dequeue_position_.load(std::memory_order_relaxed);
            }
        }

        value = cell->value;
        cell->sequence.store(position + Capacity, std::memory_order_release);
        return true;
    }

    [[nodiscard]] static constexpr std::size_t capacity() noexcept {
        return Capacity;
    }

    // Approximate under concurrent producers/consumers; intended for telemetry,
    // never for correctness decisions.
    [[nodiscard]] std::size_t size_approx() const noexcept {
        const std::size_t enqueued =
            enqueue_position_.load(std::memory_order_relaxed);
        const std::size_t dequeued =
            dequeue_position_.load(std::memory_order_relaxed);
        const std::size_t difference = enqueued - dequeued;
        return difference > Capacity ? Capacity : difference;
    }

private:
    static constexpr std::size_t mask = Capacity - 1;
    alignas(64) std::atomic<std::size_t> enqueue_position_{0};
    alignas(64) std::atomic<std::size_t> dequeue_position_{0};
    std::array<Cell, Capacity> cells_{};
};

} // namespace drogonx::runtime
