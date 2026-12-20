#pragma once

#if defined(__linux__)
#include <drogonx/http/request_writer.hpp>
#include <drogonx/http/response_parser.hpp>
#include <drogonx/http/chunked_decoder.hpp>
#include <drogonx/net/tls.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <limits>
#include <poll.h>
#include <optional>
#include <string_view>
#include <system_error>

#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

namespace drogonx::http {

enum class ClientStatus {
    complete,
    invalid_argument,
    resolve_failed,
    connect_failed,
    timeout,
    write_failed,
    read_failed,
    response_too_large,
    protocol_error
};

// Per-client footprint is (MaxRequestBytes + MaxResponseBytes +
// (MaxResponseBytes - MaxHeaderBytes)) of in-class buffers, ~2 MB by
// default; a pool of N clients therefore pins ~N x 2 MB regardless of use.
// Shrink the template parameters for memory-constrained embedders, or
// instantiate clients on demand.
template <std::size_t MaxRequestBytes = 16 * 1024,
          std::size_t MaxResponseBytes = 1024 * 1024,
          std::size_t MaxHeaders = 64,
          std::size_t MaxHeaderBytes = 32 * 1024>
class Http1Client final {
    static_assert(MaxResponseBytes > MaxHeaderBytes,
                  "response buffer must fit headers");
    static constexpr std::size_t max_response_body =
        MaxResponseBytes - MaxHeaderBytes;
    using ParsedResponse = ResponseParseResult<
        MaxHeaders, MaxHeaderBytes, max_response_body>;

public:
    Http1Client() = default;
    ~Http1Client() { disconnect(); }
    Http1Client(const Http1Client &) = delete;
    Http1Client &operator=(const Http1Client &) = delete;
    Http1Client(Http1Client &&) = delete;
    Http1Client &operator=(Http1Client &&) = delete;

    [[nodiscard]] ClientStatus perform(
        std::string_view host, std::uint16_t port,
        std::string_view method, std::string_view target,
        std::span<const HeaderView> headers = {},
        std::string_view body = {},
        std::chrono::milliseconds timeout = std::chrono::milliseconds{5000}) noexcept {
        return perform_impl(host, port, method, target, headers, body, timeout,
                            false
#if defined(DROGONX_HAS_OPENSSL)
                            , nullptr
#endif
        );
    }

    [[nodiscard]] ClientStatus perform_keep_alive(
        std::string_view host, std::uint16_t port,
        std::string_view method, std::string_view target,
        std::span<const HeaderView> headers = {},
        std::string_view body = {},
        std::chrono::milliseconds timeout = std::chrono::milliseconds{5000}) noexcept {
        return perform_impl(host, port, method, target, headers, body, timeout,
                            true
#if defined(DROGONX_HAS_OPENSSL)
                            , nullptr
#endif
        );
    }

#if defined(DROGONX_HAS_OPENSSL)
    [[nodiscard]] ClientStatus perform_tls(
        const net::TlsContext &tls_context,
        std::string_view host, std::uint16_t port,
        std::string_view method, std::string_view target,
        std::span<const HeaderView> headers = {},
        std::string_view body = {},
        std::chrono::milliseconds timeout = std::chrono::milliseconds{5000}) noexcept {
        if (tls_context.role() != net::TlsRole::client)
            return ClientStatus::invalid_argument;
        return perform_impl(host, port, method, target, headers, body, timeout,
                            false, &tls_context);
    }

    [[nodiscard]] ClientStatus perform_tls_keep_alive(
        const net::TlsContext &tls_context,
        std::string_view host, std::uint16_t port,
        std::string_view method, std::string_view target,
        std::span<const HeaderView> headers = {},
        std::string_view body = {},
        std::chrono::milliseconds timeout = std::chrono::milliseconds{5000}) noexcept {
        if (tls_context.role() != net::TlsRole::client)
            return ClientStatus::invalid_argument;
        return perform_impl(host, port, method, target, headers, body, timeout,
                            true, &tls_context);
    }
#endif

    void disconnect() noexcept {
#if defined(DROGONX_HAS_OPENSSL)
        persistent_tls_session_.reset();
        persistent_tls_context_ = nullptr;
#endif
        if (persistent_fd_ >= 0) {
            ::close(persistent_fd_);
            persistent_fd_ = -1;
        }
        persistent_host_size_ = 0;
        persistent_port_ = 0;
    }

    [[nodiscard]] bool connected() const noexcept {
        return persistent_fd_ >= 0;
    }

private:
    [[nodiscard]] ClientStatus perform_impl(
        std::string_view host, std::uint16_t port,
        std::string_view method, std::string_view target,
        std::span<const HeaderView> headers,
        std::string_view body,
        std::chrono::milliseconds timeout,
        bool keep_alive
#if defined(DROGONX_HAS_OPENSSL)
        , const net::TlsContext *tls_context
#endif
        ) noexcept {
        response_size_ = 0;
        response_ = {};
        response_available_ = false;
        if (host.empty() || host.size() >= resolver_host_.size() ||
            port == 0 || timeout.count() <= 0)
            return ClientStatus::invalid_argument;
        for (const unsigned char c : host)
            if (c <= 0x20 || c == 0x7f || c == 0)
                return ClientStatus::invalid_argument;

        std::string_view resolver_name = host;
        if (host.size() >= 2 && host.front() == '[' && host.back() == ']')
            resolver_name = host.substr(1, host.size() - 2);
        if (resolver_name.empty() || resolver_name.size() >= resolver_host_.size())
            return ClientStatus::invalid_argument;
        std::memcpy(resolver_host_.data(), resolver_name.data(), resolver_name.size());
        resolver_host_[resolver_name.size()] = '\0';

        std::array<char, 8> service{};
        const auto port_text = std::to_chars(service.data(),
                                              service.data() + service.size() - 1,
                                              port);
        if (port_text.ec != std::errc{})
            return ClientStatus::invalid_argument;
        *port_text.ptr = '\0';

        std::array<char, 320> host_header{};
        std::size_t host_size = 0;
        const bool ipv6_literal = host.find(':') != std::string_view::npos &&
                                  host.front() != '[';
        if (ipv6_literal) {
            if (!append_host(host_header, host_size, "[") ||
                !append_host(host_header, host_size, host) ||
                !append_host(host_header, host_size, "]"))
                return ClientStatus::invalid_argument;
        } else if (!append_host(host_header, host_size, host)) {
            return ClientStatus::invalid_argument;
        }
        if (!append_host(host_header, host_size, ":") ||
            !append_host(host_header, host_size,
                         std::string_view{service.data(),
                                          static_cast<std::size_t>(port_text.ptr - service.data())}))
            return ClientStatus::invalid_argument;

        RequestWriter writer{std::span<char>{request_buffer_}};
        const auto write_status = writer.write(
            method, target, std::string_view{host_header.data(), host_size},
            headers, body, keep_alive);
        if (write_status == RequestWriteStatus::invalid_method ||
            write_status == RequestWriteStatus::invalid_target ||
            write_status == RequestWriteStatus::invalid_host)
            return ClientStatus::invalid_argument;
        if (write_status != RequestWriteStatus::complete)
            return ClientStatus::write_failed;
        request_size_ = writer.size();

        // Stale-reuse retry: a keep-alive connection the peer already closed
        // fails the first exchange with write/read/EOF errors before any
        // response byte arrives. Those cases set stale_reuse_eof and the
        // exchange is redone once on a fresh connection (the failed
        // attempt's close_transport() cleared persistent_fd_, so the second
        // attempt reconnects). Only idempotent methods are replayed. The
        // lambda body below is one exchange attempt; its early returns now
        // return from the lambda (body indentation is unchanged).
        const bool replayable = method == "GET" || method == "HEAD" ||
                                method == "OPTIONS" || method == "TRACE" ||
                                method == "PUT" || method == "DELETE";
        bool stale_reuse_eof = false;
        auto exchange = [&]() noexcept -> ClientStatus {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        bool reuse_existing = keep_alive && persistent_fd_ >= 0 &&
            persistent_port_ == port &&
            persistent_host_size_ == resolver_name.size() &&
            std::memcmp(persistent_host_.data(), resolver_name.data(),
                        resolver_name.size()) == 0
#if defined(DROGONX_HAS_OPENSSL)
            && persistent_tls_context_ == tls_context
#endif
            ;
        if (!reuse_existing)
            disconnect();

        int fd = reuse_existing ? persistent_fd_ : -1;
        ClientStatus connect_status = ClientStatus::connect_failed;
        if (fd < 0) {
            addrinfo hints{};
            hints.ai_family = AF_UNSPEC;
            hints.ai_socktype = SOCK_STREAM;
            hints.ai_protocol = IPPROTO_TCP;
            addrinfo *addresses = nullptr;
            const int gai = ::getaddrinfo(resolver_host_.data(), service.data(),
                                          &hints, &addresses);
            if (gai != 0)
                return ClientStatus::resolve_failed;

            for (addrinfo *address = addresses; address != nullptr;
                 address = address->ai_next) {
                fd = ::socket(address->ai_family,
                              address->ai_socktype | SOCK_NONBLOCK | SOCK_CLOEXEC,
                              address->ai_protocol);
                if (fd < 0)
                    continue;

                int no_delay = 1;
                (void)::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY,
                                   &no_delay, sizeof(no_delay));
                const int rc = ::connect(fd, address->ai_addr,
                                         static_cast<socklen_t>(address->ai_addrlen));
                if (rc == 0) {
                    connect_status = ClientStatus::complete;
                    break;
                }
                if (errno == EINPROGRESS) {
                    if (!wait_ready(fd, POLLOUT, deadline)) {
                        connect_status = timed_out(deadline)
                                             ? ClientStatus::timeout
                                             : ClientStatus::connect_failed;
                    } else {
                        int error = 0;
                        socklen_t error_size = sizeof(error);
                        if (::getsockopt(fd, SOL_SOCKET, SO_ERROR,
                                         &error, &error_size) == 0 && error == 0) {
                            connect_status = ClientStatus::complete;
                            break;
                        }
                    }
                }
                ::close(fd);
                fd = -1;
                if (connect_status == ClientStatus::timeout)
                    break;
            }
            ::freeaddrinfo(addresses);
            if (fd < 0)
                return connect_status;

            if (keep_alive) {
                persistent_fd_ = fd;
                persistent_host_size_ = resolver_name.size();
                std::memcpy(persistent_host_.data(), resolver_name.data(),
                            resolver_name.size());
                persistent_port_ = port;
#if defined(DROGONX_HAS_OPENSSL)
                persistent_tls_context_ = tls_context;
#endif
            }
        }

#if defined(DROGONX_HAS_OPENSSL)
        std::optional<net::TlsSession> local_tls_session;
        net::TlsSession *tls_session = nullptr;
        auto close_transport = [&]() noexcept {
            if (keep_alive) {
                disconnect();
                fd = -1;
            } else {
                local_tls_session.reset();
                if (fd >= 0) {
                    ::close(fd);
                    fd = -1;
                }
            }
        };
        if (tls_context != nullptr) {
            try {
                if (keep_alive) {
                    if (!persistent_tls_session_)
                        persistent_tls_session_.emplace(*tls_context, fd, resolver_name);
                    tls_session = &*persistent_tls_session_;
                } else {
                    local_tls_session.emplace(*tls_context, fd, resolver_name);
                    tls_session = &*local_tls_session;
                }
            } catch (...) {
                close_transport();
                return ClientStatus::protocol_error;
            }

            if (!tls_session->handshake_complete()) {
                for (;;) {
                    const auto handshake = tls_session->handshake();
                    if (handshake.status == net::TlsStatus::complete)
                        break;
                    short readiness = 0;
                    if (handshake.status == net::TlsStatus::want_read)
                        readiness = POLLIN;
                    else if (handshake.status == net::TlsStatus::want_write)
                        readiness = POLLOUT;
                    else {
                        close_transport();
                        if (reuse_existing && replayable)
                            stale_reuse_eof = true;
                        return ClientStatus::protocol_error;
                    }
                    if (!wait_ready(fd, readiness, deadline)) {
                        const bool timeout_expired = timed_out(deadline);
                        close_transport();
                        return timeout_expired ? ClientStatus::timeout
                                                : ClientStatus::protocol_error;
                    }
                }
            }
        }
#else
        auto close_transport = [&]() noexcept {
            if (keep_alive) {
                disconnect();
                fd = -1;
            } else if (fd >= 0) {
                ::close(fd);
                fd = -1;
            }
        };
#endif

#if defined(DROGONX_HAS_OPENSSL)
        const ClientStatus sent = send_all(fd, deadline, tls_session);
#else
        const ClientStatus sent = send_all(fd, deadline);
#endif
        if (sent != ClientStatus::complete) {
            close_transport();
            if (reuse_existing && sent != ClientStatus::timeout && replayable)
                stale_reuse_eof = true;
            return sent;
        }

        bool eof = false;
        // NOTE: each iteration re-parses the whole response_buffer_ (and
        // re-decodes any chunked body from body_offset), so a large body
        // arriving incrementally costs O(n^2) in received bytes, bounded by
        // max_response_body. An incremental parse/decode state machine
        // would be required to remove the quadratic behavior.
        for (;;) {
            const auto parsed = parse_response<
                MaxHeaders, MaxHeaderBytes, max_response_body>(
                    std::string_view{response_buffer_.data(), response_size_},
                    method == "HEAD", eof);
            if (parsed.status == ResponseParseStatus::chunked_body) {
                const std::size_t body_offset = parsed.response.consumed_bytes;
                if (body_offset > response_size_) {
                    close_transport();
                    return ClientStatus::protocol_error;
                }
                auto decoded_output = std::span<std::byte>{
                    reinterpret_cast<std::byte *>(response_body_.data()),
                    response_body_.size()};
                const auto decoded = decode_chunked(
                    std::string_view{response_buffer_.data() + body_offset,
                                     response_size_ - body_offset},
                    decoded_output, max_response_body);
                if (decoded.status == ChunkedStatus::complete) {
                    response_ = parsed;
                    response_.status = ResponseParseStatus::complete;
                    response_.response.body = std::string_view{
                        response_body_.data(), decoded.decoded_bytes};
                    response_.response.consumed_bytes =
                        body_offset + decoded.consumed_bytes;
                    response_available_ = true;
                    if (response_.response.consumed_bytes != response_size_) {
                        response_available_ = false;
                        close_transport();
                        return ClientStatus::protocol_error;
                    }
                    if (!keep_alive ||
                        !response_allows_keep_alive(response_.response, method))
                        close_transport();
                    return ClientStatus::complete;
                }
                if (decoded.status == ChunkedStatus::body_too_large) {
                    close_transport();
                    return ClientStatus::response_too_large;
                }
                if (decoded.status == ChunkedStatus::malformed ||
                    decoded.status == ChunkedStatus::forbidden_trailer) {
                    close_transport();
                    return ClientStatus::protocol_error;
                }
            }

            if (parsed.status == ResponseParseStatus::complete) {
                const unsigned code = parsed.response.status_code;
                if (code >= 100 && code < 200) {
                    if (code == 101) {
                        close_transport();
                        return ClientStatus::protocol_error;
                    }
                    const std::size_t consumed = parsed.response.consumed_bytes;
                    if (consumed == 0 || consumed > response_size_) {
                        close_transport();
                        return ClientStatus::protocol_error;
                    }
                    const std::size_t remaining = response_size_ - consumed;
                    if (remaining != 0)
                        std::memmove(response_buffer_.data(),
                                     response_buffer_.data() + consumed, remaining);
                    response_size_ = remaining;
                    continue;
                }
                response_ = parsed;
                response_available_ = true;
                if (response_.response.consumed_bytes != response_size_) {
                    response_available_ = false;
                    close_transport();
                    return ClientStatus::protocol_error;
                }
                if (!keep_alive ||
                    !response_allows_keep_alive(response_.response, method))
                    close_transport();
                return ClientStatus::complete;
            }
            if (parsed.status == ResponseParseStatus::body_too_large ||
                parsed.status == ResponseParseStatus::header_too_large ||
                parsed.status == ResponseParseStatus::too_many_headers) {
                close_transport();
                return ClientStatus::response_too_large;
            }
            if (parsed.status == ResponseParseStatus::malformed ||
                parsed.status == ResponseParseStatus::unsupported_transfer_encoding) {
                close_transport();
                return ClientStatus::protocol_error;
            }
            if (eof) {
                close_transport();
                if (reuse_existing && response_size_ == 0 && replayable)
                    stale_reuse_eof = true;
                return ClientStatus::protocol_error;
            }
            if (response_size_ == response_buffer_.size()) {
                close_transport();
                return ClientStatus::response_too_large;
            }

            std::ptrdiff_t received = -1;
#if defined(DROGONX_HAS_OPENSSL)
            if (tls_session) {
                const auto result = tls_session->read(std::span<std::byte>{
                    reinterpret_cast<std::byte *>(response_buffer_.data() + response_size_),
                    response_buffer_.size() - response_size_});
                if (result.status == net::TlsStatus::complete) {
                    received = static_cast<std::ptrdiff_t>(result.bytes);
                } else if (result.status == net::TlsStatus::peer_closed) {
                    received = 0;
                } else if (result.status == net::TlsStatus::want_read ||
                           result.status == net::TlsStatus::want_write) {
                    const short readiness = result.status == net::TlsStatus::want_read
                                                ? POLLIN : POLLOUT;
                    if (!wait_ready(fd, readiness, deadline)) {
                        const bool timeout_expired = timed_out(deadline);
                        close_transport();
                        return timeout_expired ? ClientStatus::timeout
                                                : ClientStatus::read_failed;
                    }
                    continue;
                } else {
                    close_transport();
                    return ClientStatus::protocol_error;
                }
            } else
#endif
            {
                if (!wait_ready(fd, POLLIN, deadline)) {
                    close_transport();
                    return timed_out(deadline) ? ClientStatus::timeout
                                               : ClientStatus::read_failed;
                }
                const auto plain_received = ::recv(
                    fd, response_buffer_.data() + response_size_,
                    response_buffer_.size() - response_size_, 0);
                if (plain_received > 0)
                    received = static_cast<std::ptrdiff_t>(plain_received);
                else if (plain_received == 0)
                    received = 0;
                else if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
                    continue;
                else {
                    close_transport();
                    if (reuse_existing && response_size_ == 0 && replayable)
                        stale_reuse_eof = true;
                    return ClientStatus::read_failed;
                }
            }
            if (received > 0) {
                response_size_ += static_cast<std::size_t>(received);
                continue;
            }
            if (received == 0) {
                eof = true;
                continue;
            }
            close_transport();
            return ClientStatus::read_failed;
        }
        };

        ClientStatus status = exchange();
        if (stale_reuse_eof)
        {
            stale_reuse_eof = false;
            status = exchange();
        }
        return status;
    }

public:
    [[nodiscard]] const ParsedResponse *response() const noexcept {
        return response_available_ ? &response_ : nullptr;
    }
    [[nodiscard]] std::size_t response_bytes_received() const noexcept {
        return response_size_;
    }

private:
    [[nodiscard]] static bool header_has_token(
        std::string_view value, std::string_view wanted) noexcept {
        while (!value.empty()) {
            const std::size_t comma = value.find(',');
            std::string_view token = value.substr(0, comma);
            while (!token.empty() && (token.front() == ' ' || token.front() == '\t'))
                token.remove_prefix(1);
            while (!token.empty() && (token.back() == ' ' || token.back() == '\t'))
                token.remove_suffix(1);
            if (detail::iequals(token, wanted))
                return true;
            if (comma == std::string_view::npos)
                break;
            value.remove_prefix(comma + 1);
        }
        return false;
    }

    [[nodiscard]] static bool response_allows_keep_alive(
        const auto &response, std::string_view request_method) noexcept {
        const bool no_body = request_method == "HEAD" ||
                             response.status_code == 204 ||
                             response.status_code == 304;
        const bool content_length = !response.header("content-length").empty();
        const bool chunked =
            detail::iequals(response.header("transfer-encoding"), "chunked");
        if (!no_body && !content_length && !chunked)
            return false;

        bool connection_close = false;
        bool connection_keep_alive = false;
        for (std::size_t i = 0; i < response.header_count; ++i) {
            if (!detail::iequals(response.headers[i].name, "connection"))
                continue;
            connection_close = connection_close ||
                header_has_token(response.headers[i].value, "close");
            connection_keep_alive = connection_keep_alive ||
                header_has_token(response.headers[i].value, "keep-alive");
        }
        if (connection_close)
            return false;
        if (response.version == "HTTP/1.0")
            return connection_keep_alive;
        return response.version == "HTTP/1.1";
    }

    [[nodiscard]] static bool append_host(std::span<char> output,
                                          std::size_t &size,
                                          std::string_view value) noexcept {
        if (value.size() > output.size() - size)
            return false;
        for (const char c : value)
            output[size++] = c;
        return true;
    }

    [[nodiscard]] static bool timed_out(
        std::chrono::steady_clock::time_point deadline) noexcept {
        return std::chrono::steady_clock::now() >= deadline;
    }

    [[nodiscard]] static bool wait_ready(
        int fd, short events,
        std::chrono::steady_clock::time_point deadline) noexcept {
        for (;;) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline)
                return false;
            const auto remaining =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            const int milliseconds = remaining > 2147483647LL
                                         ? 2147483647
                                         : static_cast<int>(remaining + 1);
            pollfd descriptor{fd, events, 0};
            const int ready = ::poll(&descriptor, 1, milliseconds);
            if (ready > 0) {
                if ((descriptor.revents & (POLLERR | POLLNVAL)) != 0)
                    return false;
                if ((descriptor.revents & (events | POLLHUP)) != 0)
                    return true;
                continue;
            }
            if (ready == 0)
                return false;
            if (errno != EINTR)
                return false;
        }
    }

    [[nodiscard]] ClientStatus send_all(
        int fd, std::chrono::steady_clock::time_point deadline
#if defined(DROGONX_HAS_OPENSSL)
        , net::TlsSession *tls_session
#endif
        ) noexcept {
        std::size_t offset = 0;
        while (offset < request_size_) {
#if defined(DROGONX_HAS_OPENSSL)
            if (tls_session != nullptr) {
                const auto result = tls_session->write(std::span<const std::byte>{
                    reinterpret_cast<const std::byte *>(request_buffer_.data() + offset),
                    request_size_ - offset});
                if (result.status == net::TlsStatus::complete && result.bytes != 0) {
                    offset += result.bytes;
                    continue;
                }
                if (result.status == net::TlsStatus::want_read ||
                    result.status == net::TlsStatus::want_write) {
                    const short readiness = result.status == net::TlsStatus::want_read
                                                ? POLLIN : POLLOUT;
                    if (!wait_ready(fd, readiness, deadline))
                        return timed_out(deadline) ? ClientStatus::timeout
                                                   : ClientStatus::write_failed;
                    continue;
                }
                return ClientStatus::write_failed;
            }
#endif
            const auto sent = ::send(fd, request_buffer_.data() + offset,
                                     request_size_ - offset, MSG_NOSIGNAL);
            if (sent > 0) {
                offset += static_cast<std::size_t>(sent);
                continue;
            }
            if (sent < 0 && errno == EINTR)
                continue;
            if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                if (!wait_ready(fd, POLLOUT, deadline))
                    return timed_out(deadline) ? ClientStatus::timeout
                                               : ClientStatus::write_failed;
                continue;
            }
            return ClientStatus::write_failed;
        }
        return ClientStatus::complete;
    }

    std::array<char, 256> resolver_host_{};
    std::array<char, 256> persistent_host_{};
    std::size_t persistent_host_size_{0};
    std::uint16_t persistent_port_{0};
    int persistent_fd_{-1};
#if defined(DROGONX_HAS_OPENSSL)
    const net::TlsContext *persistent_tls_context_{nullptr};
    std::optional<net::TlsSession> persistent_tls_session_;
#endif
    std::array<char, MaxRequestBytes> request_buffer_{};
    std::array<char, MaxResponseBytes> response_buffer_{};
    std::array<char, max_response_body> response_body_{};
    std::size_t request_size_{0};
    std::size_t response_size_{0};
    ParsedResponse response_{};
    bool response_available_{false};
};
}
#endif
