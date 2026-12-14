#pragma once
#if defined(__linux__)
#include <drogonx/http/connection_state.hpp>
#include <drogonx/net/epoll_reactor.hpp>
#include <drogonx/net/tls.hpp>
#include <drogonx/runtime/bounded_worker_pool.hpp>

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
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
          std::size_t AsyncQueueCapacity = 1024>
class Http1Server final {
    static_assert(MaxConnections > 0, "server requires at least one connection slot");
    using ConnectionState = Http1Connection<
        RxCapacity, TxCapacity, MaxHeaders, MaxHeaderBytes>;
    using Request = RequestView<MaxHeaders, MaxHeaderBytes, RxCapacity - MaxHeaderBytes>;

public:
    using Handler = bool (*)(void *, const Request &, std::span<char>,
                             std::size_t &, bool keep_alive) noexcept;

    explicit Http1Server(Handler handler, void *context = nullptr)
        : handler_(handler), handler_context_(context),
          connections_(std::make_unique<Connection[]>(MaxConnections)) {
        if (handler_ == nullptr)
            throw std::invalid_argument("Http1Server requires a request handler");
        for (auto &connection : std::span<Connection>{connections_.get(), MaxConnections})
            connection.owner = this;
    }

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

    // Enable bounded asynchronous handler execution before start(). The same
    // Handler is then invoked on a fixed worker pool; it must be thread-safe.
    // If the task queue is full, the connection is closed as explicit overload
    // backpressure rather than blocking the epoll loop or allocating more work.
    void enable_async_workers(std::size_t worker_count) {
        if (listener_fd_ >= 0 || stopped_ || async_pool_)
            throw std::logic_error("async workers must be enabled once before start");
        async_pool_ = std::make_unique<runtime::BoundedWorkerPool<AsyncQueueCapacity>>(worker_count);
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
        while (!stop_requested_.load(std::memory_order_acquire)) {
            if (reactor_.run_once(std::chrono::milliseconds{1000}) < 0) {
                stop_requested_.store(true, std::memory_order_release);
                break;
            }
            drain_async_completions();
        }
        stop_on_loop_thread();
    }

    void request_stop() noexcept {
        stop_requested_.store(true, std::memory_order_release);
        reactor_.wake();
    }

    [[nodiscard]] std::size_t active_connections() const noexcept {
        std::size_t count = 0;
        for (const auto &connection : std::span<const Connection>{connections_.get(), MaxConnections})
            if (connection.active) ++count;
        return count;
    }

private:
    struct Connection {
        Http1Server *owner{nullptr};
        int fd{-1};
        bool active{false};
        bool peer_half_closed{false};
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
    };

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

            Connection *slot = nullptr;
            for (auto &candidate : std::span<Connection>{connections_.get(), MaxConnections}) {
                if (!candidate.active) { slot = &candidate; break; }
            }
            if (slot == nullptr) {
                ::close(fd);
                continue;
            }

            slot->state = ConnectionState{};
            slot->fd = fd;
            slot->active = true;
            slot->peer_half_closed = false;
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
                    close_connection(*slot);
                }
            }
#endif
        }
    }

    void connection_event(Connection &connection, std::uint32_t events) noexcept {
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
        while (connection.active && !connection.async_pending &&
               !connection.state.response_pending()) {
            std::ptrdiff_t received = -1;
#if defined(DROGONX_HAS_OPENSSL)
            if (connection.tls) {
                const auto result = connection.tls->read(std::span<std::byte>{
                    reinterpret_cast<std::byte *>(connection.read_buffer.data()),
                    connection.read_buffer.size()});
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
                                                   connection.read_buffer.size(), 0);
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
        static constexpr char response[] =
            "HTTP/1.1 503 Service Unavailable\r\n"
            "Content-Length: 0\r\n"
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
        server->reactor_.wake();
    }

    void drain_async_completions() noexcept {
        if (!async_pool_)
            return;
        for (auto &connection :
             std::span<Connection>{connections_.get(), MaxConnections}) {
            if (!connection.async_done.exchange(false, std::memory_order_acq_rel))
                continue;
            if (!connection.active || !connection.async_pending)
                continue;
            connection.async_pending = false;
            if (connection.peer_half_closed)
                connection.close_after_response = true;
            if (connection.async_abort || !connection.async_success ||
                !connection.state.begin_response(
                    std::span<const char>{connection.response_buffer.data(),
                                          connection.async_response_size})) {
                close_connection(connection);
                continue;
            }
            if (!reactor_.modify(connection.registration, EPOLLOUT | EPOLLRDHUP)) {
                close_connection(connection);
                continue;
            }
            write_ready(connection);
        }
    }

#if defined(DROGONX_HAS_OPENSSL)
    void drive_tls_handshake(Connection &connection) noexcept {
        if (!connection.active || !connection.tls)
            return;
        const auto result = connection.tls->handshake();
        if (result.status == net::TlsStatus::complete) {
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
        connection.tls.reset();
        connection.tls_handshake_pending = false;
        connection.tls_read_wait_write = false;
        connection.tls_write_wait_read = false;
#endif
        ::close(connection.fd);
        connection.fd = -1;
        connection.active = false;
        connection.state = ConnectionState{};
        connection.peer_half_closed = false;
        connection.close_after_response = false;
        connection.async_pending = false;
        connection.async_abort = false;
        connection.async_keep_alive = false;
        connection.async_done.store(false, std::memory_order_relaxed);
    }

    void stop_on_loop_thread() noexcept {
        if (stopped_) return;
        stopped_ = true;
        // Join worker callbacks before reclaiming their connection contexts.
        if (async_pool_)
            async_pool_->stop();
        if (listener_fd_ >= 0) {
            (void)reactor_.remove(listener_registration_);
            ::close(listener_fd_);
            listener_fd_ = -1;
        }
        for (auto &connection : std::span<Connection>{connections_.get(), MaxConnections})
            close_connection(connection);
    }

    Handler handler_{nullptr};
    void *handler_context_{nullptr};
    net::EpollReactor reactor_;
    std::unique_ptr<Connection[]> connections_;
    std::unique_ptr<runtime::BoundedWorkerPool<AsyncQueueCapacity>> async_pool_;
#if defined(DROGONX_HAS_OPENSSL)
    const net::TlsContext *tls_context_{nullptr};
#endif
    int listener_fd_{-1};
    net::EpollReactor::Registration listener_registration_{};
    std::atomic<bool> stop_requested_{false};
    bool stopped_{false};
};
} // namespace drogonx::http
#endif // __linux__
