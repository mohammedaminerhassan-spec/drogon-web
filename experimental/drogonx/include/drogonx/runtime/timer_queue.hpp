#pragma once
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace drogonx::runtime {
// Fixed-capacity min-heap timer queue. Scheduling/cancellation/expiry use no
// dynamic memory. Timer callbacks run on the caller's thread and must be noexcept.
template <std::size_t Capacity>
class TimerQueue final {
    static_assert(Capacity > 0, "timer capacity must be non-zero");
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;
    using TimerId = std::uint64_t;
    using Callback = void (*)(void *) noexcept;

    struct TimerHandle { TimerId id{0}; [[nodiscard]] explicit operator bool() const noexcept { return id != 0; } };

    [[nodiscard]] TimerHandle schedule(TimePoint deadline, Callback callback,
                                       void *context = nullptr) noexcept {
        if (callback == nullptr || size_ == Capacity || next_id_ == 0) return {};
        const Entry entry{deadline, next_id_++, callback, context};
        heap_[size_] = entry;
        sift_up(size_++);
        return {entry.id};
    }

    [[nodiscard]] bool cancel(TimerHandle handle) noexcept {
        if (!handle) return false;
        for (std::size_t i = 0; i < size_; ++i) {
            if (heap_[i].id != handle.id) continue;
            --size_;
            if (i != size_) {
                heap_[i] = heap_[size_];
                if (i != 0 && before(heap_[i], heap_[(i - 1) / 2])) sift_up(i);
                else sift_down(i);
            }
            return true;
        }
        return false;
    }

    [[nodiscard]] std::size_t run_expired(TimePoint now) noexcept {
        std::size_t fired = 0;
        while (size_ != 0 && heap_[0].deadline <= now) {
            const Entry current = pop_top();
            current.callback(current.context);
            ++fired;
        }
        return fired;
    }

    [[nodiscard]] std::optional<TimePoint> next_deadline() const noexcept {
        if (size_ == 0) return std::nullopt;
        return heap_[0].deadline;
    }
    [[nodiscard]] std::size_t size() const noexcept { return size_; }
    [[nodiscard]] static constexpr std::size_t capacity() noexcept { return Capacity; }

private:
    struct Entry { TimePoint deadline; TimerId id; Callback callback; void *context; };
    [[nodiscard]] static bool before(const Entry &a, const Entry &b) noexcept {
        return a.deadline < b.deadline || (a.deadline == b.deadline && a.id < b.id);
    }
    void sift_up(std::size_t index) noexcept {
        while (index != 0) {
            const std::size_t parent = (index - 1) / 2;
            if (!before(heap_[index], heap_[parent])) break;
            const Entry tmp = heap_[index]; heap_[index] = heap_[parent]; heap_[parent] = tmp;
            index = parent;
        }
    }
    void sift_down(std::size_t index) noexcept {
        for (;;) {
            const std::size_t left = index * 2 + 1;
            if (left >= size_) return;
            const std::size_t right = left + 1;
            const std::size_t smallest = right < size_ && before(heap_[right], heap_[left])
                                             ? right : left;
            if (!before(heap_[smallest], heap_[index])) return;
            const Entry tmp = heap_[index]; heap_[index] = heap_[smallest]; heap_[smallest] = tmp;
            index = smallest;
        }
    }
    [[nodiscard]] Entry pop_top() noexcept {
        const Entry top = heap_[0];
        --size_;
        if (size_ != 0) { heap_[0] = heap_[size_]; sift_down(0); }
        return top;
    }

    std::array<Entry, Capacity> heap_{};
    std::size_t size_{0};
    TimerId next_id_{1};
};
} // namespace drogonx::runtime
