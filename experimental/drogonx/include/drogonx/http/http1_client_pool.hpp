#pragma once

#if defined(__linux__)

#include <drogonx/http/http1_client.hpp>

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <vector>

namespace drogonx::http {

// Bounded pool of independently-owned HTTP/1 client sessions. Each lease has
// exclusive access to one Http1Client, so its persistent TCP/TLS connection can
// be reused sequentially without a mutex in the request I/O path.
//
// Prefer one pool per upstream origin. perform_keep_alive()/perform_tls_keep_alive()
// reuse the leased client's connection for sequential requests to the same peer.
// Response views point into the leased client and must be consumed/copied before
// releasing the lease. Pool acquisition is blocking; use acquire_for() when a
// bounded wait is required.
template <std::size_t Capacity,
          std::size_t MaxRequestBytes = 16 * 1024,
          std::size_t MaxResponseBytes = 4 * 1024 * 1024,
          std::size_t MaxHeaders = 64,
          std::size_t MaxHeaderBytes = 32 * 1024>
class Http1ClientPool final {
    static_assert(Capacity > 0, "HTTP client pool capacity must be non-zero");

public:
    using Client = Http1Client<MaxRequestBytes, MaxResponseBytes,
                               MaxHeaders, MaxHeaderBytes>;

private:
    struct State {
        explicit State(std::size_t count)
            : clients(std::make_unique<Client[]>(count)) {
            available.reserve(count);
            for (std::size_t i = 0; i < count; ++i)
                available.push_back(count - i - 1);
        }

        std::unique_ptr<Client[]> clients;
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

        [[nodiscard]] explicit operator bool() const noexcept {
            return state_ != nullptr;
        }

        [[nodiscard]] Client *get() noexcept {
            return state_ ? &state_->clients[index_] : nullptr;
        }

        [[nodiscard]] const Client *get() const noexcept {
            return state_ ? &state_->clients[index_] : nullptr;
        }

        [[nodiscard]] Client *operator->() noexcept { return get(); }
        [[nodiscard]] Client &operator*() noexcept { return *get(); }

        void release() noexcept {
            if (!state_)
                return;
            bool disconnect_client = false;
            {
                std::lock_guard lock(state_->mutex);
                if (state_->closed)
                    disconnect_client = true;
                else
                    state_->available.push_back(index_);
            }
            if (disconnect_client)
                state_->clients[index_].disconnect();
            state_->changed.notify_one();
            state_.reset();
        }

    private:
        friend class Http1ClientPool;

        Lease(std::shared_ptr<State> state, std::size_t index) noexcept
            : state_(std::move(state)), index_(index) {}

        std::shared_ptr<State> state_;
        std::size_t index_{0};
    };

    explicit Http1ClientPool()
        : state_(std::make_shared<State>(Capacity)) {}

    ~Http1ClientPool() { close(); }

    Http1ClientPool(const Http1ClientPool &) = delete;
    Http1ClientPool &operator=(const Http1ClientPool &) = delete;
    Http1ClientPool(Http1ClientPool &&) = delete;
    Http1ClientPool &operator=(Http1ClientPool &&) = delete;

    [[nodiscard]] Lease acquire() {
        std::unique_lock lock(state_->mutex);
        state_->changed.wait(lock, [this] {
            return state_->closed || !state_->available.empty();
        });
        if (state_->closed)
            return {};
        const std::size_t index = state_->available.back();
        state_->available.pop_back();
        return Lease{state_, index};
    }

    template <typename Rep, typename Period>
    [[nodiscard]] Lease acquire_for(
        const std::chrono::duration<Rep, Period> &timeout) {
        std::unique_lock lock(state_->mutex);
        const bool ready = state_->changed.wait_for(lock, timeout, [this] {
            return state_->closed || !state_->available.empty();
        });
        if (!ready || state_->closed)
            return {};
        const std::size_t index = state_->available.back();
        state_->available.pop_back();
        return Lease{state_, index};
    }

    // Prevent new leases and wake all blocked acquirers. Idle sessions are
    // disconnected immediately; checked-out sessions close when their leases die.
    void close() noexcept {
        {
            std::lock_guard lock(state_->mutex);
            if (state_->closed)
                return;
            state_->closed = true;
            for (const std::size_t index : state_->available)
                state_->clients[index].disconnect();
            state_->available.clear();
        }
        state_->changed.notify_all();
    }

    [[nodiscard]] constexpr std::size_t capacity() const noexcept {
        return Capacity;
    }

    [[nodiscard]] std::size_t available() const noexcept {
        std::lock_guard lock(state_->mutex);
        return state_->available.size();
    }

    [[nodiscard]] bool closed() const noexcept {
        std::lock_guard lock(state_->mutex);
        return state_->closed;
    }

private:
    std::shared_ptr<State> state_;
};

} // namespace drogonx::http

#endif // __linux__
