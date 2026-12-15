#pragma once
#if defined(__linux__)
#include <drogonx/http/connection_state.hpp>
#include <drogonx/http/http_router.hpp>
#include <drogonx/net/epoll_reactor.hpp>
#include <drogonx/net/tls.hpp>
#include <drogonx/ws/websocket_handshake.hpp>
#include <drogonx/ws/websocket_session.hpp>
#include <drogonx/runtime/bounded_worker_pool.hpp>
#include <drogonx/runtime/bounded_mpmc_queue.hpp>

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <memory_resource>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <system_error>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace drogonx::http {

// Linux non-blocking HTTP/1 server. Connection/request/response buffers are
// preallocated per slot. One event-loop thread owns start/run/stop and reactor
// registration. request_stop() is the only cross-thread control operation.
template <std::size_t MaxConnections = 128,
          std::size_t RxCapacity = 64 * 1024,
          std::size_t TxCapacity = 64 * 1024,
          std::size_t MaxHeaders = 64,
          std::size_t MaxHeaderBytes = 16 * 1024,
          std::size_t AsyncQueueCapacity = 1024,
          std::size_t MaxWebSocketMessageBytes = (RxCapacity > 14 ? RxCapacity - 14 : 0)>
class Http1Server final {
    static_assert(MaxConnections > 0, "server requires at least one connection slot");
    static_assert(AsyncQueueCapacity >= 2 &&
                  (AsyncQueueCapacity & (AsyncQueueCapacity - 1)) == 0,
                  "async queue capacity must be a power of two");
    static_assert(RxCapacity > 14, "receive capacity must fit a WebSocket frame header");
    static_assert(MaxWebSocketMessageBytes > 0 &&
                  MaxWebSocketMessageBytes <= RxCapacity - 14,
                  "WebSocket message limit must fit the bounded receive buffer");
    using ConnectionState = Http1Connection<
        RxCapacity, TxCapacity, MaxHeaders, MaxHeaderBytes>;
    using Request = RequestView<MaxHeaders, MaxHeaderBytes, RxCapacity - MaxHeaderBytes>;
    using Router = HttpRouter<MaxHeaders, MaxHeaderBytes,
                              RxCapacity - MaxHeaderBytes>;
    using WebSocketState = ws::WebSocketSession<MaxWebSocketMessageBytes, RxCapacity>;

public:
    using Handler = bool (*)(void *, const Request &, std::span<char>,
                             std::size_t &, bool keep_alive) noexcept;
    using WebSocketHandler = bool (*)(void *, std::uint8_t,
        std::span<const std::byte>, std::span<std::byte>,
        std::size_t &, std::uint8_t &) noexcept;

    struct StatsSnapshot {
        std::uint64_t accepted_connections{0};
        std::uint64_t rejected_connections{0};
        std::uint64_t closed_connections{0};
        std::uint64_t active_connections{0};
        std::uint64_t requests{0};
        std::uint64_t malformed_requests{0};
        std::uint64_t overload_responses{0};
        std::uint64_t async_completions{0};
        std::uint64_t async_completion_overflows{0};
        std::uint64_t bytes_received{0};
        std::uint64_t bytes_sent{0};
        std::uint64_t tls_handshakes_completed{0};
        std::uint64_t tls_handshakes_failed{0};
        std::uint64_t websocket_upgrades{0};
        std::uint64_t websocket_messages{0};
        std::uint64_t websocket_pings{0};
    };


    explicit Http1Server(
        Handler handler, void *context = nullptr,
        std::pmr::memory_resource *connection_resource =
            std::pmr::get_default_resource())
        : handler_(handler), handler_context_(context),
          connections_(allocate_connections(connection_resource)) {
        if (handler_ == nullptr)
            throw std::invalid_argument("Http1Server requires a request handler");
        for (std::size_t i = 0; i < MaxConnections; ++i) {
            connections_[i].owner = this;
            free_slots_[i] = MaxConnections - i - 1;
        }
    }

    explicit Http1Server(Router &router)
        : Http1Server(&Router::dispatch, &router) {}

    // Enable TLS for every accepted connection. The caller owns the context
    // and must keep it alive until the server has stopped.
#if defined(DROGONX_HAS_OPENSSL)
    void enable_tls(const net::TlsContext &context) {
        if (listener_fd_ >= 0 || stopped_ || tls_context_ != nullptr)
            throw std::logic_error("TLS must be enabled once before server start");
        if (context.role() != net::TlsRole::server)
            throw std::invalid_argument("HTTP server requires a server TLS context");
        tls_context_ = &context;
    }
#endif

    // Enable RFC 6455 Upgrade handling before start(). The callback executes
    // synchronously on the event-loop thread and must not block.
#if defined(DROGONX_HAS_OPENSSL)
    void enable_websocket(WebSocketHandler handler, void *context = nullptr) {
        if (listener_fd_ >= 0 || stopped_ || websocket_handler_ != nullptr)
            throw std::logic_error("WebSocket handler must be enabled once before start");
        if (handler == nullptr)
            throw std::invalid_argument("WebSocket handler cannot be null");
        websocket_handler_ = handler;
        websocket_context_ = context;
    }
#endif

    // Reuse the listener address/port across independent server instances.
    // Required for Http1ServerGroup; configure before start().
    void set_reuse_port(bool enabled) {
        if (listener_fd_ >= 0 || stopped_)
            throw std::logic_error("SO_REUSEPORT must be configured before start");
#if defined(SO_REUSEPORT)
        reuse_port_ = enabled;
#else
        if (enabled)
            throw std::runtime_error("SO_REUSEPORT is not available on this platform");
        reuse_port_ = false;
#endif
    }

    // Idle keep-alive/WebSocket connection timeout. Zero disables the policy.
    // Configure before start(); async handlers are excluded while they own request views.
    void set_idle_timeout(std::chrono::milliseconds timeout) {
        if (listener_fd_ >= 0 || stopped_)
            throw std::logic_error("idle timeout must be configured before start");
        if (timeout.count() < 0)
            throw std::invalid_argument("idle timeout cannot be negative");
        idle_timeout_ = timeout;
    }

    // Enable bounded asynchronous handler execution before start(). The same
    // Handler is then invoked on a fixed worker pool; it must be thread-safe.
    // If the task queue is full, the connection is rejected with an explicit
    // 503 + Retry-After overload response rather than blocking the epoll loop,
    // allocating more work, or silently dropping the request.
    void enable_async_workers(std::size_t worker_count) {
        if (listener_fd_ >= 0 || stopped_ || async_pool_)
            throw std::logic_error("async workers must be enabled once before start");
        auto completions =
            std::make_unique<runtime::BoundedMpmcQueue<Connection *, AsyncQueueCapacity>>();
        auto pool =
            std::make_unique<runtime::BoundedWorkerPool<AsyncQueueCapacity>>(worker_count);
        async_completions_ = std::move(completions);
        async_pool_ = std::move(pool);
    }

    ~Http1Server() { stop_on_loop_thread(); }
    Http1Server(const Http1Server &) = delete;
    Http1Server &operator=(const Http1Server &) = delete;

    // Returns the actual bound port (useful when port == 0).
    [[nodiscard]] std::uint16_t start(std::uint16_t port,
                                      std::string_view address = "0.0.0.0") {
        if (listener_fd_ >= 0 || stopped_)
            throw std::logic_error("Http1Server cannot be started in its current state");
        if (address.empty() || address.size() >= INET_ADDRSTRLEN)
            throw std::invalid_argument("invalid IPv4 bind address");

        const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (fd < 0)
            throw std::system_error(errno, std::generic_category(), "socket");
        int reuse = 1;
        if (::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) != 0) {
            const int error = errno;
            ::close(fd);
            throw std::system_error(error, std::generic_category(), "setsockopt");
        }
        if (reuse_port_) {
#if defined(SO_REUSEPORT)
            if (::setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &reuse, sizeof(reuse)) != 0) {
                const int error = errno;
                ::close(fd);
                throw std::system_error(error, std::generic_category(), "SO_REUSEPORT");
            }
#else
            ::close(fd);
            throw std::runtime_error("SO_REUSEPORT is not available on this platform");
#endif
        }

        sockaddr_in endpoint{};
        endpoint.sin_family = AF_INET;
        endpoint.sin_port = htons(port);
        std::array<char, INET_ADDRSTRLEN> address_buffer{};
        std::memcpy(address_buffer.data(), address.data(), address.size());
        if (::inet_pton(AF_INET, address_buffer.data(), &endpoint.sin_addr) != 1) {
            ::close(fd);
            throw std::invalid_argument("invalid IPv4 bind address");
        }
        if (::bind(fd, reinterpret_cast<const sockaddr *>(&endpoint), sizeof(endpoint)) != 0 ||
            ::listen(fd, SOMAXCONN) != 0) {
            const int error = errno;
            ::close(fd);
            throw std::system_error(error, std::generic_category(), "bind/listen");
        }

        socklen_t endpoint_size = sizeof(endpoint);
        if (::getsockname(fd, reinterpret_cast<sockaddr *>(&endpoint), &endpoint_size) != 0) {
            const int error = errno;
            ::close(fd);
            throw std::system_error(error, std::generic_category(), "getsockname");
        }

        listener_fd_ = fd;
        listener_registration_ = {fd, &Http1Server::listener_ready, this};
        if (!reactor_.add(listener_registration_, EPOLLIN)) {
            const int error = errno;
            ::close(listener_fd_);
            listener_fd_ = -1;
            throw std::system_error(error, std::generic_category(), "epoll add listener");
        }
        return ntohs(endpoint.sin_port);
    }

    // Run on the thread that called start(). request_stop() may be called from
    // another thread; cleanup and descriptor ownership stay on this loop thread.
    void run() noexcept {
        bool graceful_stopping = false;
        std::chrono::steady_clock::time_point graceful_deadline{};
        while (!stop_requested_.load(std::memory_order_acquire)) {
            if (!graceful_stopping &&
                graceful_stop_requested_.exchange(false, std::memory_order_acq_rel)) {
                graceful_stopping = true;
                graceful_deadline = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds{
                        graceful_timeout_ms_.load(std::memory_order_relaxed)};
                begin_graceful_stop();
            }

            if (graceful_stopping) {
                if (active_connection_count_.load(std::memory_order_acquire) == 0 ||
                    std::chrono::steady_clock::now() >= graceful_deadline)
                    break;
            }

            auto wait_duration = std::chrono::milliseconds{1000};
            if (idle_timeout_.count() > 0) {
                wait_duration = idle_timeout_ / 4;
                if (wait_duration < std::chrono::milliseconds{1})
                    wait_duration = std::chrono::milliseconds{1};
                if (wait_duration > std::chrono::milliseconds{100})
                    wait_duration = std::chrono::milliseconds{100};
            }
            if (graceful_stopping) {
                const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                    graceful_deadline - std::chrono::steady_clock::now());
                if (remaining < wait_duration)
                    wait_duration = remaining > std::chrono::milliseconds{1}
                                        ? remaining : std::chrono::milliseconds{1};
            }

            if (reactor_.run_once(wait_duration) < 0) {
                stop_requested_.store(true, std::memory_order_release);
                break;
            }
            drain_async_completions();
            close_idle_connections();
        }
        stop_on_loop_thread();
    }

    void request_stop() noexcept {
        stop_requested_.store(true, std::memory_order_release);
        reactor_.wake();
    }

    // Stop accepting new clients, drain in-flight HTTP/async responses and
    // close WebSockets with 1001. At the deadline remaining sockets are closed.
    // Worker callbacks must still return before the server can be destroyed.
    void request_graceful_stop(std::chrono::milliseconds timeout =
                                   std::chrono::milliseconds{5000}) noexcept {
        const auto now = std::chrono::steady_clock::now();
        const auto maximum = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::time_point::max() - now);
        if (timeout.count() < 0)
            timeout = std::chrono::milliseconds{0};
        if (timeout > maximum)
            timeout = maximum;
        graceful_timeout_ms_.store(timeout.count(), std::memory_order_relaxed);
        graceful_stop_requested_.store(true, std::memory_order_release);
        reactor_.wake();
    }

    [[nodiscard]] std::size_t active_connections() const noexcept {
        return static_cast<std::size_t>(
            active_connection_count_.load(std::memory_order_relaxed));
    }

    [[nodiscard]] StatsSnapshot stats() const noexcept {
        return {
            accepted_connections_.load(std::memory_order_relaxed),
            rejected_connections_.load(std::memory_order_relaxed),
            closed_connections_.load(std::memory_order_relaxed),
            active_connection_count_.load(std::memory_order_relaxed),
            requests_.load(std::memory_order_relaxed),
            malformed_requests_.load(std::memory_order_relaxed),
            overload_responses_.load(std::memory_order_relaxed),
            async_completions_processed_.load(std::memory_order_relaxed),
            async_completion_overflows_.load(std::memory_order_relaxed),
            bytes_received_.load(std::memory_order_relaxed),
            bytes_sent_.load(std::memory_order_relaxed),
            tls_handshakes_completed_.load(std::memory_order_relaxed),
            tls_handshakes_failed_.load(std::memory_order_relaxed),
            websocket_upgrades_.load(std::memory_order_relaxed),
            websocket_messages_.load(std::memory_order_relaxed),
            websocket_pings_.load(std::memory_order_relaxed)
        };
    }

private:
    struct WebSocketStorage {
        WebSocketState session{true};
        std::array<std::byte, MaxWebSocketMessageBytes> payload_buffer{};
    };

    struct Connection {
        Http1Server *owner{nullptr};
        int fd{-1};
        bool active{false};
        bool peer_half_closed{false};
        std::chrono::steady_clock::time_point last_activity{};
        bool close_after_response{false};
        bool async_pending{false};
        bool async_abort{false};
#if defined(DROGONX_HAS_OPENSSL)
        std::optional<net::TlsSession> tls;
        bool tls_handshake_pending{false};
        bool tls_read_wait_write{false};
        bool tls_write_wait_read{false};
#endif
        bool async_success{false};
        bool async_keep_alive{false};
        std::size_t async_response_size{0};
        std::atomic<bool> async_done{false};
        net::EpollReactor::Registration registration{};
        ConnectionState state{};
        std::array<char, 16 * 1024> read_buffer{};
        std::array<char, TxCapacity> response_buffer{};
#if defined(DROGONX_HAS_OPENSSL)
        bool websocket{false};
        bool websocket_handshake_pending{false};
        bool websocket_close_after_write{false};
        bool websocket_read_paused_for_write{false};
        bool websocket_shutdown_pending{false};
        std::size_t websocket_output_size{0};
        std::size_t websocket_output_offset{0};
        // Large WebSocket buffers are allocated only after a successful Upgrade.
        std::unique_ptr<WebSocketStorage> websocket_storage;
#endif
    };

    struct ConnectionDeleter {
        std::pmr::memory_resource *resource{nullptr};
        std::size_t count{0};

        void operator()(Connection *connections) const noexcept {
            if (connections == nullptr)
                return;
            for (std::size_t i = count; i > 0; --i)
                std::destroy_at(connections + (i - 1));
            resource->deallocate(connections, sizeof(Connection) * count,
                                 alignof(Connection));
        }
    };

    using ConnectionTable = std::unique_ptr<Connection[], ConnectionDeleter>;

    [[nodiscard]] static ConnectionTable allocate_connections(
        std::pmr::memory_resource *resource) {
        if (resource == nullptr)
            throw std::invalid_argument("connection memory resource cannot be null");
        if (MaxConnections >
            static_cast<std::size_t>(-1) / sizeof(Connection))
            throw std::bad_array_new_length();

        constexpr std::size_t bytes = sizeof(Connection) * MaxConnections;
        auto *connections = static_cast<Connection *>(
            resource->allocate(bytes, alignof(Connection)));
        std::size_t constructed = 0;
        try {
            for (; constructed < MaxConnections; ++constructed)
                std::construct_at(connections + constructed);
        } catch (...) {
            for (std::size_t i = constructed; i > 0; --i)
                std::destroy_at(connections + (i - 1));
            resource->deallocate(connections, bytes, alignof(Connection));
            throw;
        }
        return ConnectionTable{
            connections, ConnectionDeleter{resource, MaxConnections}};
    }

public:
    [[nodiscard]] static constexpr std::size_t
    connection_memory_requirement() noexcept {
        static_assert(MaxConnections <=
                      std::numeric_limits<std::size_t>::max() / sizeof(Connection),
                      "connection table memory requirement overflows size_t");
        return sizeof(Connection) * MaxConnections;
    }

    [[nodiscard]] static constexpr std::size_t
    connection_memory_alignment() noexcept {
        return alignof(Connection);
    }

private:
    static void listener_ready(void *context, int, std::uint32_t events) noexcept {
        auto *server = static_cast<Http1Server *>(context);
        if ((events & EPOLLIN) != 0) server->accept_ready();
    }

    static void connection_ready(void *context, int, std::uint32_t events) noexcept {
        auto *connection = static_cast<Connection *>(context);
        if (connection->owner != nullptr)
            connection->owner->connection_event(*connection, events);
    }

    void accept_ready() noexcept {
        for (;;) {
            sockaddr_in peer{};
            socklen_t peer_size = sizeof(peer);
            const int fd = ::accept4(listener_fd_, reinterpret_cast<sockaddr *>(&peer),
                                     &peer_size, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (fd < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) return;
                return;
            }

            accepted_connections_.fetch_add(1, std::memory_order_relaxed);
            if (free_slot_count_ == 0) {
                rejected_connections_.fetch_add(1, std::memory_order_relaxed);
                ::close(fd);
                continue;
            }
            Connection *slot = &connections_[free_slots_[--free_slot_count_]];

            slot->state = ConnectionState{};
            slot->fd = fd;
            slot->active = true;
            active_connection_count_.fetch_add(1, std::memory_order_relaxed);
            slot->peer_half_closed = false;
            slot->last_activity = std::chrono::steady_clock::now();
            slot->close_after_response = false;
            slot->async_pending = false;
            slot->async_abort = false;
            slot->async_success = false;
            slot->async_keep_alive = false;
            slot->async_response_size = 0;
            slot->async_done.store(false, std::memory_order_relaxed);
#if defined(DROGONX_HAS_OPENSSL)
            slot->tls.reset();
            slot->tls_handshake_pending = false;
            slot->tls_read_wait_write = false;
            slot->tls_write_wait_read = false;
            slot->websocket = false;
            slot->websocket_handshake_pending = false;
            slot->websocket_close_after_write = false;
            slot->websocket_read_paused_for_write = false;
            slot->websocket_shutdown_pending = false;
            slot->websocket_output_size = 0;
            slot->websocket_output_offset = 0;
            slot->websocket_storage.reset();
#endif
            slot->owner = this;
            slot->registration = {fd, &Http1Server::connection_ready, slot};
            if (!reactor_.add(slot->registration, EPOLLIN | EPOLLRDHUP)) {
                close_connection(*slot);
                continue;
            }
#if defined(DROGONX_HAS_OPENSSL)
            if (tls_context_ != nullptr) {
                try {
                    slot->tls.emplace(*tls_context_, fd);
                    slot->tls_handshake_pending = true;
                    drive_tls_handshake(*slot);
                } catch (...) {
                    tls_handshakes_failed_.fetch_add(1, std::memory_order_relaxed);
                    close_connection(*slot);
                }
            }
#endif
        }
    }

    void connection_event(Connection &connection, std::uint32_t events) noexcept {
        if ((events & (EPOLLIN | EPOLLOUT)) != 0)
            connection.last_activity = std::chrono::steady_clock::now();
#if defined(DROGONX_HAS_OPENSSL)
        if (connection.tls_handshake_pending) {
            if ((events & (EPOLLERR | EPOLLHUP | EPOLLRDHUP)) != 0) {
                close_connection(connection);
                return;
            }
            if ((events & (EPOLLIN | EPOLLOUT)) != 0)
                drive_tls_handshake(connection);
            return;
        }
#endif
        if (connection.async_pending) {
            if ((events & (EPOLLERR | EPOLLHUP)) != 0)
                connection.async_abort = true;
            if ((events & EPOLLRDHUP) != 0)
                connection.peer_half_closed = true;
            return;
        }
        if ((events & EPOLLERR) != 0) {
            close_connection(connection);
            return;
        }
        if ((events & EPOLLRDHUP) != 0)
            connection.peer_half_closed = true;

#if defined(DROGONX_HAS_OPENSSL)
        if (connection.tls && connection.tls_write_wait_read &&
            (events & EPOLLIN) != 0) {
            write_ready(connection);
        } else if (connection.tls && connection.tls_read_wait_write &&
                   (events & EPOLLOUT) != 0) {
            read_ready(connection);
        } else
#endif
        {
            if ((events & EPOLLIN) != 0)
                read_ready(connection);
            if (!connection.active)
                return;
            if ((events & EPOLLOUT) != 0)
                write_ready(connection);
        }
        if (!connection.active)
            return;
        if ((events & EPOLLHUP) != 0 && !connection.state.response_pending())
            close_connection(connection);
    }

    void read_ready(Connection &connection) noexcept {
#if defined(DROGONX_HAS_OPENSSL)
        if (connection.websocket) {
            websocket_read_ready(connection);
            return;
        }
#endif
        while (connection.active && !connection.async_pending &&
               !connection.state.response_pending()) {
            const std::size_t buffered = connection.state.buffered_input();
            if (buffered >= RxCapacity) {
                close_connection(connection);
                return;
            }
            const std::size_t read_capacity =
                (RxCapacity - buffered < connection.read_buffer.size())
                    ? RxCapacity - buffered : connection.read_buffer.size();
            std::ptrdiff_t received = -1;
#if defined(DROGONX_HAS_OPENSSL)
            if (connection.tls) {
                const auto result = connection.tls->read(std::span<std::byte>{
                    reinterpret_cast<std::byte *>(connection.read_buffer.data()),
                    read_capacity});
                if (result.status == net::TlsStatus::complete) {
                    received = static_cast<std::ptrdiff_t>(result.bytes);
                    connection.tls_read_wait_write = false;
                } else if (result.status == net::TlsStatus::want_read) {
                    connection.tls_read_wait_write = false;
                    (void)reactor_.modify(connection.registration, EPOLLIN | EPOLLRDHUP);
                    return;
                } else if (result.status == net::TlsStatus::want_write) {
                    connection.tls_read_wait_write = true;
                    (void)reactor_.modify(connection.registration, EPOLLOUT | EPOLLRDHUP);
                    return;
                } else {
                    close_connection(connection);
                    return;
                }
            } else
#endif
            {
                const auto plain_received = ::recv(connection.fd, connection.read_buffer.data(),
                                                   read_capacity, 0);
                if (plain_received > 0)
                    received = static_cast<std::ptrdiff_t>(plain_received);
                else if (plain_received == 0) {
                    close_connection(connection);
                    return;
                } else if (errno == EINTR) {
                    continue;
                } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    return;
                } else {
                    close_connection(connection);
                    return;
                }
            }
            if (received > 0) {
                connection.last_activity = std::chrono::steady_clock::now();
                bytes_received_.fetch_add(static_cast<std::uint64_t>(received),
                                          std::memory_order_relaxed);
                const auto status = connection.state.feed(
                    std::span<const char>{connection.read_buffer.data(),
                                          static_cast<std::size_t>(received)});
                if (status == ConnectionStatus::request_ready) {
                    prepare_response(connection);
                    if (connection.active && !connection.async_pending)
                        write_ready(connection);
                    return;
                }
                if (status != ConnectionStatus::need_more) {
                    malformed_requests_.fetch_add(1, std::memory_order_relaxed);
                    close_connection(connection);
                    return;
                }
                continue;
            }
            if (received == 0) {
                close_connection(connection);
                return;
            }
            close_connection(connection);
            return;
        }
    }

    [[nodiscard]] static bool token_present(std::string_view value,
                                            std::string_view wanted) noexcept {
        while (!value.empty()) {
            const std::size_t comma = value.find(',');
            std::string_view token = value.substr(
                0, comma == std::string_view::npos ? value.size() : comma);
            while (!token.empty() && (token.front() == ' ' || token.front() == '\t'))
                token.remove_prefix(1);
            while (!token.empty() && (token.back() == ' ' || token.back() == '\t'))
                token.remove_suffix(1);
            if (token.size() == wanted.size()) {
                bool equal = true;
                for (std::size_t i = 0; i < token.size(); ++i) {
                    unsigned char c = static_cast<unsigned char>(token[i]);
                    if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c + 32);
                    if (c != static_cast<unsigned char>(wanted[i])) { equal = false; break; }
                }
                if (equal) return true;
            }
            if (comma == std::string_view::npos) break;
            value.remove_prefix(comma + 1);
        }
        return false;
    }

    void prepare_response(Connection &connection) noexcept {
        const Request *request = connection.state.request();
        if (request == nullptr) {
            close_connection(connection);
            return;
        }
        requests_.fetch_add(1, std::memory_order_relaxed);

#if defined(DROGONX_HAS_OPENSSL)
        if (websocket_handler_ != nullptr &&
            !request->header("upgrade").empty()) {
            const auto handshake = ws::write_websocket_handshake(
                *request, std::span<char>{connection.response_buffer});
            if (handshake.status != ws::HandshakeStatus::accepted) {
                close_connection(connection);
                return;
            }
            connection.websocket_handshake_pending = true;
            connection.websocket_output_size = handshake.response_bytes;
            connection.websocket_output_offset = 0;
            connection.websocket_close_after_write = false;
            if (!reactor_.modify(connection.registration, EPOLLOUT | EPOLLRDHUP)) {
                close_connection(connection);
                return;
            }
            websocket_write_ready(connection);
            return;
        }
#endif

        const auto connection_header = request->header("connection");
        bool keep_alive = request->version == "HTTP/1.1";
        if (token_present(connection_header, "close"))
            keep_alive = false;
        else if (request->version == "HTTP/1.0")
            keep_alive = token_present(connection_header, "keep-alive");
        if (connection.peer_half_closed)
            keep_alive = false;
        connection.close_after_response = !keep_alive;

        if (async_pool_) {
            connection.async_pending = true;
            connection.async_abort = false;
            connection.async_keep_alive = keep_alive;
            connection.async_done.store(false, std::memory_order_relaxed);
            // Stop reading while worker code holds views into the connection buffer.
            if (!reactor_.modify(connection.registration, EPOLLRDHUP)) {
                connection.async_pending = false;
                close_connection(connection);
                return;
            }
            if (!async_pool_->submit({&Http1Server::run_async_handler, &connection})) {
                connection.async_pending = false;
                reject_overloaded(connection);
            }
            return;
        }

        std::size_t response_size = 0;
        const bool handled = handler_(handler_context_, *request,
            std::span<char>{connection.response_buffer}, response_size, keep_alive);
        if (!handled || response_size == 0 || response_size > TxCapacity ||
            !connection.state.begin_response(
                std::span<const char>{connection.response_buffer.data(), response_size})) {
            close_connection(connection);
            return;
        }
        if (!reactor_.modify(connection.registration, EPOLLOUT | EPOLLRDHUP))
            close_connection(connection);
    }

    void reject_overloaded(Connection &connection) noexcept {
        overload_responses_.fetch_add(1, std::memory_order_relaxed);
        static constexpr char response[] =
            "HTTP/1.1 503 Service Unavailable\r\n"
            "Content-Length: 0\r\n"
            "Retry-After: 1\r\n"
            "Connection: close\r\n\r\n";
        connection.close_after_response = true;
        if (!connection.state.begin_response(
                std::span<const char>{response, sizeof(response) - 1}) ||
            !reactor_.modify(connection.registration, EPOLLOUT | EPOLLRDHUP)) {
            close_connection(connection);
            return;
        }
        write_ready(connection);
    }

    static void run_async_handler(void *context) noexcept {
        auto *connection = static_cast<Connection *>(context);
        Http1Server *server = connection->owner;
        const Request *request = connection->state.request();
        std::size_t response_size = 0;
        bool handled = false;
        if (request != nullptr) {
            handled = server->handler_(server->handler_context_, *request,
                std::span<char>{connection->response_buffer},
                response_size, connection->async_keep_alive);
        }
        connection->async_success =
            handled && response_size != 0 && response_size <= TxCapacity;
        connection->async_response_size =
            connection->async_success ? response_size : 0;
        connection->async_done.store(true, std::memory_order_release);
        if (server->async_completions_ == nullptr ||
            !server->async_completions_->try_push(connection)) {
            server->async_completion_overflow_.store(true, std::memory_order_release);
            server->async_completion_overflows_.fetch_add(
                1, std::memory_order_relaxed);
        }
        server->reactor_.wake();
    }

    void finish_async_completion(Connection &connection) noexcept {
        if (!connection.async_done.exchange(false, std::memory_order_acq_rel))
            return;
        async_completions_processed_.fetch_add(1, std::memory_order_relaxed);
        if (!connection.active || !connection.async_pending)
            return;
        connection.async_pending = false;
        connection.last_activity = std::chrono::steady_clock::now();
        if (connection.peer_half_closed)
            connection.close_after_response = true;
        if (connection.async_abort || !connection.async_success ||
            !connection.state.begin_response(
                std::span<const char>{connection.response_buffer.data(),
                                      connection.async_response_size})) {
            close_connection(connection);
            return;
        }
        if (!reactor_.modify(connection.registration, EPOLLOUT | EPOLLRDHUP)) {
            close_connection(connection);
            return;
        }
        write_ready(connection);
    }

    void drain_async_completions() noexcept {
        if (!async_pool_)
            return;

        Connection *completed = nullptr;
        while (async_completions_ != nullptr &&
               async_completions_->try_pop(completed)) {
            if (completed != nullptr)
                finish_async_completion(*completed);
        }

        // async_done remains authoritative. Scan the fixed table only if the
        // bounded completion ring overflowed; normal draining is O(completions).
        if (async_completion_overflow_.exchange(false, std::memory_order_acq_rel)) {
            for (auto &connection :
                 std::span<Connection>{connections_.get(), MaxConnections})
                finish_async_completion(connection);
        }
    }

#if defined(DROGONX_HAS_OPENSSL)
    [[nodiscard]] bool queue_websocket_frame(
        Connection &connection, std::uint8_t opcode,
        std::span<const std::byte> payload, bool close_after_write = false) noexcept {
        std::size_t written = 0;
        auto output = std::span<std::byte>{
            reinterpret_cast<std::byte *>(connection.response_buffer.data()),
            connection.response_buffer.size()};
        if (ws::encode_frame(opcode, true, payload, false, {}, output, written) !=
            ws::EncodeStatus::complete) {
            close_connection(connection);
            return false;
        }
        connection.websocket_output_size = written;
        connection.websocket_output_offset = 0;
        connection.websocket_close_after_write = close_after_write;
        if (!reactor_.modify(connection.registration, EPOLLOUT | EPOLLRDHUP)) {
            close_connection(connection);
            return false;
        }
        websocket_write_ready(connection);
        return connection.active;
    }

    void queue_websocket_close(Connection &connection, std::uint16_t code) noexcept {
        const std::array<std::byte, 2> payload{
            static_cast<std::byte>((code >> 8) & 0xffU),
            static_cast<std::byte>(code & 0xffU)};
        (void)queue_websocket_frame(connection, 8, payload, true);
    }

    void websocket_read_ready(Connection &connection) noexcept {
        while (connection.active && connection.websocket &&
               connection.websocket_storage != nullptr &&
               connection.websocket_output_size == 0) {
            // Always drain already-buffered frames before reading another socket chunk.
            const auto event = connection.websocket_storage->session.next();
            switch (event.status) {
                case ws::SessionStatus::need_more:
                    break;

                case ws::SessionStatus::pong:
                    continue;

                case ws::SessionStatus::ping:
                    websocket_pings_.fetch_add(1, std::memory_order_relaxed);
                    (void)queue_websocket_frame(connection, 10, event.payload);
                    if (!connection.active)
                        return;
                    if (connection.websocket_output_size != 0) {
                        connection.websocket_read_paused_for_write = true;
                        return;
                    }
                    continue;

                case ws::SessionStatus::close:
                    (void)queue_websocket_frame(connection, 8, event.payload, true);
                    return;

                case ws::SessionStatus::message: {
                    websocket_messages_.fetch_add(1, std::memory_order_relaxed);
                    std::size_t reply_size = 0;
                    std::uint8_t reply_opcode = event.opcode;
                    const bool handled = websocket_handler_(
                        websocket_context_, event.opcode, event.payload,
                        std::span<std::byte>{connection.websocket_storage->payload_buffer},
                        reply_size, reply_opcode);
                    if (!handled || reply_size > connection.websocket_storage->payload_buffer.size() ||
                        (reply_opcode != 1 && reply_opcode != 2) ||
                        (reply_opcode == 1 &&
                         !WebSocketState::is_valid_utf8(
                             std::span<const std::byte>{
                                 connection.websocket_storage->payload_buffer.data(), reply_size}))) {
                        queue_websocket_close(connection, 1011);
                        return;
                    }

                    (void)queue_websocket_frame(connection, reply_opcode,
                        std::span<const std::byte>{
                            connection.websocket_storage->payload_buffer.data(), reply_size});
                    if (!connection.active)
                        return;
                    if (connection.websocket_output_size != 0) {
                        connection.websocket_read_paused_for_write = true;
                        return;
                    }
                    continue;
                }

                case ws::SessionStatus::message_too_large:
                    queue_websocket_close(connection, 1009);
                    return;

                case ws::SessionStatus::protocol_error:
                    queue_websocket_close(connection, 1002);
                    return;

                case ws::SessionStatus::input_full:
                    queue_websocket_close(connection, 1009);
                    return;
            }

            const std::size_t buffered =
                connection.websocket_storage->session.buffered_input();
            if (buffered >= RxCapacity) {
                queue_websocket_close(connection, 1009);
                return;
            }
            const std::size_t read_capacity =
                (RxCapacity - buffered < connection.read_buffer.size())
                    ? RxCapacity - buffered : connection.read_buffer.size();

            std::ptrdiff_t received = -1;
            if (connection.tls) {
                const auto result = connection.tls->read(std::span<std::byte>{
                    reinterpret_cast<std::byte *>(connection.read_buffer.data()),
                    read_capacity});
                if (result.status == net::TlsStatus::complete) {
                    received = static_cast<std::ptrdiff_t>(result.bytes);
                    connection.tls_read_wait_write = false;
                } else if (result.status == net::TlsStatus::want_read) {
                    connection.tls_read_wait_write = false;
                    (void)reactor_.modify(connection.registration, EPOLLIN | EPOLLRDHUP);
                    return;
                } else if (result.status == net::TlsStatus::want_write) {
                    connection.tls_read_wait_write = true;
                    (void)reactor_.modify(connection.registration, EPOLLOUT | EPOLLRDHUP);
                    return;
                } else {
                    close_connection(connection);
                    return;
                }
            } else {
                const auto plain_received = ::recv(
                    connection.fd, connection.read_buffer.data(), read_capacity, 0);
                if (plain_received > 0)
                    received = static_cast<std::ptrdiff_t>(plain_received);
                else if (plain_received < 0 && errno == EINTR)
                    continue;
                else if (plain_received < 0 &&
                         (errno == EAGAIN || errno == EWOULDBLOCK))
                    return;
                else {
                    close_connection(connection);
                    return;
                }
            }

            if (received <= 0) {
                close_connection(connection);
                return;
            }
            bytes_received_.fetch_add(static_cast<std::uint64_t>(received),
                                      std::memory_order_relaxed);
            connection.last_activity = std::chrono::steady_clock::now();
            if (!connection.websocket_storage->session.feed(std::span<const std::byte>{
                    reinterpret_cast<const std::byte *>(connection.read_buffer.data()),
                    static_cast<std::size_t>(received)})) {
                queue_websocket_close(connection, 1009);
                return;
            }
        }
    }

    void websocket_write_ready(Connection &connection) noexcept {
        while (connection.active &&
               connection.websocket_output_offset < connection.websocket_output_size) {
            const char *data = connection.response_buffer.data() +
                               connection.websocket_output_offset;
            const std::size_t remaining = connection.websocket_output_size -
                                          connection.websocket_output_offset;
            std::ptrdiff_t sent = -1;
            if (connection.tls) {
                const auto result = connection.tls->write(std::span<const std::byte>{
                    reinterpret_cast<const std::byte *>(data), remaining});
                if (result.status == net::TlsStatus::complete) {
                    sent = static_cast<std::ptrdiff_t>(result.bytes);
                    connection.tls_write_wait_read = false;
                } else if (result.status == net::TlsStatus::want_write) {
                    connection.tls_write_wait_read = false;
                    (void)reactor_.modify(connection.registration, EPOLLOUT | EPOLLRDHUP);
                    return;
                } else if (result.status == net::TlsStatus::want_read) {
                    connection.tls_write_wait_read = true;
                    (void)reactor_.modify(connection.registration, EPOLLIN | EPOLLRDHUP);
                    return;
                } else {
                    close_connection(connection);
                    return;
                }
            } else {
                const auto plain_sent = ::send(
                    connection.fd, data, remaining, MSG_NOSIGNAL);
                if (plain_sent > 0)
                    sent = static_cast<std::ptrdiff_t>(plain_sent);
                else if (plain_sent < 0 && errno == EINTR)
                    continue;
                else if (plain_sent < 0 &&
                         (errno == EAGAIN || errno == EWOULDBLOCK))
                    return;
                else {
                    close_connection(connection);
                    return;
                }
            }

            if (sent <= 0) {
                close_connection(connection);
                return;
            }
            bytes_sent_.fetch_add(static_cast<std::uint64_t>(sent),
                                  std::memory_order_relaxed);
            connection.last_activity = std::chrono::steady_clock::now();
            connection.websocket_output_offset += static_cast<std::size_t>(sent);
        }

        if (!connection.active)
            return;
        connection.websocket_output_size = 0;
        connection.websocket_output_offset = 0;

        if (connection.websocket_handshake_pending) {
            connection.websocket_handshake_pending = false;
            try {
                connection.websocket_storage = std::make_unique<WebSocketStorage>();
            } catch (...) {
                close_connection(connection);
                return;
            }
            connection.websocket = true;
            websocket_upgrades_.fetch_add(1, std::memory_order_relaxed);
            if (connection.websocket_shutdown_pending) {
                connection.websocket_shutdown_pending = false;
                queue_websocket_close(connection, 1001);
                return;
            }
            if (!reactor_.modify(connection.registration, EPOLLIN | EPOLLRDHUP))
                close_connection(connection);
            return;
        }

        if (connection.websocket_shutdown_pending) {
            connection.websocket_shutdown_pending = false;
            queue_websocket_close(connection, 1001);
            return;
        }

        if (connection.websocket_close_after_write) {
            close_connection(connection);
            return;
        }

        if (!reactor_.modify(connection.registration, EPOLLIN | EPOLLRDHUP)) {
            close_connection(connection);
            return;
        }
        if (connection.websocket_read_paused_for_write) {
            connection.websocket_read_paused_for_write = false;
            websocket_read_ready(connection);
        }
    }
#endif

#if defined(DROGONX_HAS_OPENSSL)
    void drive_tls_handshake(Connection &connection) noexcept {
        if (!connection.active || !connection.tls)
            return;
        const auto result = connection.tls->handshake();
        if (result.status == net::TlsStatus::complete) {
            tls_handshakes_completed_.fetch_add(1, std::memory_order_relaxed);
            connection.tls_handshake_pending = false;
            connection.tls_read_wait_write = false;
            connection.tls_write_wait_read = false;
            if (!reactor_.modify(connection.registration, EPOLLIN | EPOLLRDHUP))
                close_connection(connection);
        } else if (result.status == net::TlsStatus::want_read) {
            if (!reactor_.modify(connection.registration, EPOLLIN | EPOLLRDHUP))
                close_connection(connection);
        } else if (result.status == net::TlsStatus::want_write) {
            if (!reactor_.modify(connection.registration, EPOLLOUT | EPOLLRDHUP))
                close_connection(connection);
        } else {
            close_connection(connection);
        }
    }
#endif

    void write_ready(Connection &connection) noexcept {
#if defined(DROGONX_HAS_OPENSSL)
        if (connection.websocket || connection.websocket_handshake_pending) {
            websocket_write_ready(connection);
            return;
        }
#endif
        while (connection.active) {
            const auto output = connection.state.pending_output();
            if (!output.empty()) {
                std::ptrdiff_t sent = -1;
#if defined(DROGONX_HAS_OPENSSL)
                if (connection.tls) {
                    const auto result = connection.tls->write(std::span<const std::byte>{
                        reinterpret_cast<const std::byte *>(output.data()),
                        output.size()});
                    if (result.status == net::TlsStatus::complete) {
                        sent = static_cast<std::ptrdiff_t>(result.bytes);
                        connection.tls_write_wait_read = false;
                    } else if (result.status == net::TlsStatus::want_write) {
                        connection.tls_write_wait_read = false;
                        (void)reactor_.modify(connection.registration, EPOLLOUT | EPOLLRDHUP);
                        return;
                    } else if (result.status == net::TlsStatus::want_read) {
                        connection.tls_write_wait_read = true;
                        (void)reactor_.modify(connection.registration, EPOLLIN | EPOLLRDHUP);
                        return;
                    } else {
                        close_connection(connection);
                        return;
                    }
                } else
#endif
                {
                    const auto plain_sent = ::send(connection.fd, output.data(),
                                                   output.size(), MSG_NOSIGNAL);
                    if (plain_sent > 0)
                        sent = static_cast<std::ptrdiff_t>(plain_sent);
                    else if (plain_sent < 0 && errno == EINTR)
                        continue;
                    else if (plain_sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
                        return;
                    else {
                        close_connection(connection);
                        return;
                    }
                }
                if (sent > 0) {
                    connection.last_activity = std::chrono::steady_clock::now();
                    bytes_sent_.fetch_add(static_cast<std::uint64_t>(sent),
                                          std::memory_order_relaxed);
                    (void)connection.state.consume_output(static_cast<std::size_t>(sent));
                    continue;
                }
                close_connection(connection);
                return;
            }

            if (connection.close_after_response) {
                close_connection(connection);
                return;
            }

            const auto status = connection.state.complete_response();
            if (status == ConnectionStatus::request_ready) {
                prepare_response(connection);
                if (!connection.active || connection.async_pending) return;
                continue;
            }
            if (status == ConnectionStatus::need_more) {
                if (!reactor_.modify(connection.registration, EPOLLIN | EPOLLRDHUP))
                    close_connection(connection);
                return;
            }
            close_connection(connection);
            return;
        }
    }

    void close_connection(Connection &connection) noexcept {
        if (!connection.active) return;
        (void)reactor_.remove(connection.registration);
#if defined(DROGONX_HAS_OPENSSL)
        if (connection.tls_handshake_pending)
            tls_handshakes_failed_.fetch_add(1, std::memory_order_relaxed);
        connection.tls.reset();
        connection.tls_handshake_pending = false;
        connection.tls_read_wait_write = false;
        connection.tls_write_wait_read = false;
        connection.websocket = false;
        connection.websocket_handshake_pending = false;
        connection.websocket_close_after_write = false;
        connection.websocket_read_paused_for_write = false;
        connection.websocket_shutdown_pending = false;
        connection.websocket_output_size = 0;
        connection.websocket_output_offset = 0;
        connection.websocket_storage.reset();
#endif
        ::close(connection.fd);
        connection.fd = -1;
        connection.active = false;
        const auto slot_index = static_cast<std::size_t>(
            &connection - connections_.get());
        if (slot_index < MaxConnections && free_slot_count_ < MaxConnections)
            free_slots_[free_slot_count_++] = slot_index;
        active_connection_count_.fetch_sub(1, std::memory_order_relaxed);
        closed_connections_.fetch_add(1, std::memory_order_relaxed);
        connection.state = ConnectionState{};
        connection.peer_half_closed = false;
        connection.close_after_response = false;
        connection.async_pending = false;
        connection.async_abort = false;
        connection.async_keep_alive = false;
        connection.async_done.store(false, std::memory_order_relaxed);
    }

    void close_listener() noexcept {
        if (listener_fd_ >= 0) {
            (void)reactor_.remove(listener_registration_);
            ::close(listener_fd_);
            listener_fd_ = -1;
        }
    }

    void begin_graceful_stop() noexcept {
        close_listener();
        for (auto &connection :
             std::span<Connection>{connections_.get(), MaxConnections}) {
            if (!connection.active)
                continue;
            if (connection.async_pending) {
                connection.close_after_response = true;
                continue;
            }
#if defined(DROGONX_HAS_OPENSSL)
            if (connection.websocket_handshake_pending) {
                connection.websocket_shutdown_pending = true;
                continue;
            }
            if (connection.websocket) {
                if (connection.websocket_close_after_write)
                    continue;
                if (connection.websocket_output_size != 0) {
                    connection.websocket_shutdown_pending = true;
                } else {
                    queue_websocket_close(connection, 1001);
                }
                continue;
            }
            if (connection.tls_handshake_pending) {
                close_connection(connection);
                continue;
            }
#endif
            if (connection.state.response_pending()) {
                connection.close_after_response = true;
                continue;
            }
            close_connection(connection);
        }
    }

    void close_idle_connections() noexcept {
        if (idle_timeout_.count() <= 0)
            return;
        const auto now = std::chrono::steady_clock::now();
        for (auto &connection :
             std::span<Connection>{connections_.get(), MaxConnections}) {
            if (!connection.active || connection.async_pending)
                continue;
            if (now - connection.last_activity >= idle_timeout_)
                close_connection(connection);
        }
    }

    void stop_on_loop_thread() noexcept {
        if (stopped_) return;
        stopped_ = true;
        // Join worker callbacks before reclaiming their connection contexts.
        if (async_pool_)
            async_pool_->stop();
        close_listener();
        for (auto &connection : std::span<Connection>{connections_.get(), MaxConnections})
            close_connection(connection);
    }

    Handler handler_{nullptr};
    void *handler_context_{nullptr};
    net::EpollReactor reactor_;
    ConnectionTable connections_;
    std::array<std::size_t, MaxConnections> free_slots_{};
    std::size_t free_slot_count_{MaxConnections};
    std::unique_ptr<runtime::BoundedWorkerPool<AsyncQueueCapacity>> async_pool_;
    std::unique_ptr<runtime::BoundedMpmcQueue<
        Connection *, AsyncQueueCapacity>> async_completions_;
    std::atomic<bool> async_completion_overflow_{false};
#if defined(DROGONX_HAS_OPENSSL)
    const net::TlsContext *tls_context_{nullptr};
    WebSocketHandler websocket_handler_{nullptr};
    void *websocket_context_{nullptr};
#endif
    int listener_fd_{-1};
    std::chrono::milliseconds idle_timeout_{0};
    bool reuse_port_{false};
    net::EpollReactor::Registration listener_registration_{};
    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> graceful_stop_requested_{false};
    std::atomic<std::int64_t> graceful_timeout_ms_{5000};
    bool stopped_{false};

    std::atomic<std::uint64_t> accepted_connections_{0};
    std::atomic<std::uint64_t> rejected_connections_{0};
    std::atomic<std::uint64_t> closed_connections_{0};
    std::atomic<std::uint64_t> active_connection_count_{0};
    std::atomic<std::uint64_t> requests_{0};
    std::atomic<std::uint64_t> malformed_requests_{0};
    std::atomic<std::uint64_t> overload_responses_{0};
    std::atomic<std::uint64_t> async_completions_processed_{0};
    std::atomic<std::uint64_t> async_completion_overflows_{0};
    std::atomic<std::uint64_t> bytes_received_{0};
    std::atomic<std::uint64_t> bytes_sent_{0};
    std::atomic<std::uint64_t> tls_handshakes_completed_{0};
    std::atomic<std::uint64_t> tls_handshakes_failed_{0};
    std::atomic<std::uint64_t> websocket_upgrades_{0};
    std::atomic<std::uint64_t> websocket_messages_{0};
    std::atomic<std::uint64_t> websocket_pings_{0};
};
} // namespace drogonx::http
#endif // __linux__
