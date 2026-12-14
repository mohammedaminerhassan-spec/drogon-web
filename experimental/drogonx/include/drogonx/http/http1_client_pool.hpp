#pragma once

#if defined(__linux__)

#include <drogonx/db/connection_pool.hpp>
#include <drogonx/http/http1_client.hpp>

#include <chrono>
#include <cstddef>
#include <memory>
#include <utility>

namespace drogonx::http {

// Bounded pool of independent synchronous HTTP clients. Each lease gives
// exclusive ownership of one client/socket so callers can safely keep and reuse
// one HTTP/TLS connection across sequential requests. The pool never pipelines
// requests on a single client and never grows beyond its configured capacity.
// Acquisition uses a mutex/condition variable and may block; do not call acquire()
// from an event-loop thread.
template <std::size_t Capacity,
          std::size_t MaxRequestBytes = 16 * 1024,
          std::size_t MaxResponseBytes = 4 * 1024 * 1024,
          std::size_t MaxHeaders = 64,
          std::size_t MaxHeaderBytes = 32 * 1024>
class Http1ClientPool final {
    static_assert(Capacity > 0, "HTTP client pool capacity must be non-zero");

public:
    using Client = Http1Client<
        MaxRequestBytes, MaxResponseBytes, MaxHeaders, MaxHeaderBytes>;
    using ClientHandle = std::unique_ptr<Client>;
    using Pool = db::ConnectionPool<ClientHandle>;

    class Lease final {
    public:
        Lease() = default;
        Lease(const Lease &) = delete;
        Lease &operator=(const Lease &) = delete;
        Lease(Lease &&) noexcept = default;
        Lease &operator=(Lease &&) noexcept = default;

        [[nodiscard]] explicit operator bool() const noexcept {
            return static_cast<bool>(lease_);
        }

        [[nodiscard]] Client *get() noexcept {
            return lease_ ? lease_->get() : nullptr;
        }
        [[nodiscard]] Client &operator*() noexcept {
            return *lease_->get();
        }
        [[nodiscard]] const Client &operator*() const noexcept {
            return *lease_->get();
        }
        [[nodiscard]] Client *operator->() noexcept {
            return lease_ ? lease_->get() : nullptr;
        }
    private:
        friend class Http1ClientPool;
        explicit Lease(typename Pool::Lease lease) noexcept
            : lease_(std::move(lease)) {}

        typename Pool::Lease lease_;
    };

    Http1ClientPool()
        : pool_(Capacity, [](std::size_t) {
              return std::make_unique<Client>();
          }) {}

    ~Http1ClientPool() = default;
    Http1ClientPool(const Http1ClientPool &) = delete;
    Http1ClientPool &operator=(const Http1ClientPool &) = delete;
    Http1ClientPool(Http1ClientPool &&) = delete;
    Http1ClientPool &operator=(Http1ClientPool &&) = delete;

    [[nodiscard]] Lease acquire() {
        return Lease{pool_.acquire()};
    }

    template <typename Rep, typename Period>
    [[nodiscard]] Lease acquire_for(
        const std::chrono::duration<Rep, Period> &timeout) {
        return Lease{pool_.acquire_for(timeout)};
    }

    // Reject future acquisitions and wake blocked waiters. Outstanding leases
    // retain shared pool state and remain valid until their own destruction.
    void close() noexcept {
        pool_.close();
    }

    [[nodiscard]] constexpr std::size_t capacity() const noexcept {
        return Capacity;
    }

    [[nodiscard]] std::size_t available() const noexcept {
        return pool_.available();
    }

};

} // namespace drogonx::http

#endif // __linux__
