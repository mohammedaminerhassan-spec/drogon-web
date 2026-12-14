#pragma once
#if defined(__linux__)
#include <drogonx/http/connection_state.hpp>
#include <drogonx/net/epoll_reactor.hpp>

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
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
          std::size_t MaxHeaderBytes = 16 * 1024>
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
            slot->owner = this;
            slot->registration = {fd, &Http1Server::connection_ready, slot};
            if (!reactor_.add(slot->registration, EPOLLIN | EPOLLRDHUP))
                close_connection(*slot);
        }
    }

    void connection_event(Connection &connection, std::uint32_t events) noexcept {
        if ((events & EPOLLERR) != 0) {
            close_connection(connection);
            return;
        }
        if ((events & EPOLLRDHUP) != 0)
            connection.peer_half_closed = true;

        if ((events & EPOLLIN) != 0)
            read_ready(connection);
        if (!connection.active)
            return;
        if ((events & EPOLLOUT) != 0)
            write_ready(connection);
        if (!connection.active)
            return;
        if ((events & EPOLLHUP) != 0 && !connection.state.response_pending())
            close_connection(connection);
    }

    void read_ready(Connection &connection) noexcept {
        while (connection.active && !connection.state.response_pending()) {
            const auto received = ::recv(connection.fd, connection.read_buffer.data(),
                                         connection.read_buffer.size(), 0);
            if (received > 0) {
                const auto status = connection.state.feed(
                    std::span<const char>{connection.read_buffer.data(),
                                          static_cast<std::size_t>(received)});
                if (status == ConnectionStatus::request_ready) {
                    prepare_response(connection);
                    if (connection.active) write_ready(connection);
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
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return;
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

    void write_ready(Connection &connection) noexcept {
        while (connection.active) {
            const auto output = connection.state.pending_output();
            if (!output.empty()) {
                const auto sent = ::send(connection.fd, output.data(), output.size(), MSG_NOSIGNAL);
                if (sent > 0) {
                    (void)connection.state.consume_output(static_cast<std::size_t>(sent));
                    continue;
                }
                if (sent < 0 && errno == EINTR) continue;
                if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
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
                if (!connection.active) return;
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
        ::close(connection.fd);
        connection.fd = -1;
        connection.active = false;
        connection.state = ConnectionState{};
        connection.peer_half_closed = false;
        connection.close_after_response = false;
    }

    void stop_on_loop_thread() noexcept {
        if (stopped_) return;
        stopped_ = true;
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
    int listener_fd_{-1};
    net::EpollReactor::Registration listener_registration_{};
    std::atomic<bool> stop_requested_{false};
    bool stopped_{false};
};
} // namespace drogonx::http
#endif // __linux__
