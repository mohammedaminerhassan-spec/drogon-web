#pragma once
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace drogonx::db {
// Bounded blocking pool. A mutex/CV is intentional: database operations may
// block, so the pool does not advertise itself as lock-free. Leases keep shared
// state alive if the pool owner closes while a connection is still checked out.
template <typename Connection>
class ConnectionPool final {
    struct State {
        std::vector<Connection> connections;
        std::vector<std::size_t> available;
        mutable std::mutex mutex;
        std::condition_variable changed;
        bool closed{false};
    };
public:
    class Lease final {
    public:
        Lease() = default;
        ~Lease() { release(); }
        Lease(const Lease &) = delete;
        Lease &operator=(const Lease &) = delete;
        Lease(Lease &&other) noexcept
            : state_(std::move(other.state_)), index_(other.index_) {}
        Lease &operator=(Lease &&other) noexcept {
            if (this != &other) {
                release();
                state_ = std::move(other.state_);
                index_ = other.index_;
            }
            return *this;
        }
        [[nodiscard]] explicit operator bool() const noexcept { return !!state_; }
        [[nodiscard]] Connection *operator->() noexcept { return &state_->connections[index_]; }
        [[nodiscard]] Connection &operator*() noexcept { return state_->connections[index_]; }
    private:
        friend class ConnectionPool;
        Lease(std::shared_ptr<State> state, std::size_t index) noexcept
            : state_(std::move(state)), index_(index) {}
        void release() noexcept {
            if (!state_) return;
            {
                std::lock_guard lock(state_->mutex);
                if (!state_->closed) state_->available.push_back(index_);
            }
            state_->changed.notify_one();
            state_.reset();
        }
        std::shared_ptr<State> state_;
        std::size_t index_{0};
    };

    template <typename Factory>
    explicit ConnectionPool(std::size_t capacity, Factory &&factory)
        : state_(std::make_shared<State>()) {
        if (capacity == 0) throw std::invalid_argument("pool capacity must be non-zero");
        state_->connections.reserve(capacity);
        state_->available.reserve(capacity);
        for (std::size_t i = 0; i < capacity; ++i) {
            state_->connections.emplace_back(factory(i));
            state_->available.push_back(i);
        }
    }

    ~ConnectionPool() { close(); }
    ConnectionPool(const ConnectionPool &) = delete;
    ConnectionPool &operator=(const ConnectionPool &) = delete;

    [[nodiscard]] Lease acquire() {
        std::unique_lock lock(state_->mutex);
        state_->changed.wait(lock, [this] {
            return state_->closed || !state_->available.empty();
        });
        if (state_->closed) return {};
        const std::size_t index = state_->available.back();
        state_->available.pop_back();
        return Lease{state_, index};
    }

    template <typename Rep, typename Period>
    [[nodiscard]] Lease acquire_for(const std::chrono::duration<Rep, Period> &timeout) {
        std::unique_lock lock(state_->mutex);
        const bool ready = state_->changed.wait_for(lock, timeout, [this] {
            return state_->closed || !state_->available.empty();
        });
        if (!ready || state_->closed) return {};
        const std::size_t index = state_->available.back();
        state_->available.pop_back();
        return Lease{state_, index};
    }

    void close() noexcept {
        {
            std::lock_guard lock(state_->mutex);
            state_->closed = true;
        }
        state_->changed.notify_all();
    }
    [[nodiscard]] std::size_t capacity() const noexcept { return state_->connections.size(); }
    [[nodiscard]] std::size_t available() const noexcept {
        std::lock_guard lock(state_->mutex);
        return state_->available.size();
    }
private:
    std::shared_ptr<State> state_;
};
} // namespace drogonx::db
