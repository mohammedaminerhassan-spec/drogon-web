#if defined(__linux__)

#include <drogonx/http/http1_server.hpp>
#include <drogonx/http/response_writer.hpp>
#include <drogonx/http/response_parser.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <iomanip>
#include <iostream>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using Server = drogonx::http::Http1Server<256, 16 * 1024, 4096, 32, 2048>;
using Request = drogonx::http::RequestView<32, 2048, 14 * 1024>;

bool benchmark_handler(void *, const Request &, std::span<char> output,
                       std::size_t &response_size, bool keep_alive) noexcept
{
    drogonx::http::ResponseWriter writer{output};
    if (writer.write(200, "OK", {}, "ok", keep_alive) !=
        drogonx::http::WriteStatus::complete)
        return false;
    response_size = writer.size();
    return true;
}

[[nodiscard]] bool send_all(int fd, std::string_view data) noexcept
{
    std::size_t offset = 0;
    while (offset < data.size()) {
        const auto sent = ::send(fd, data.data() + offset,
                                 data.size() - offset, MSG_NOSIGNAL);
        if (sent > 0) {
            offset += static_cast<std::size_t>(sent);
            continue;
        }
        if (sent < 0 && errno == EINTR)
            continue;
        return false;
    }
    return true;
}

[[nodiscard]] bool receive_one_response(
    int fd, std::array<char, 4096> &buffer) noexcept
{
    std::size_t size = 0;
    for (;;) {
        const auto parsed = drogonx::http::parse_response<16, 2048, 1024>(
            std::string_view{buffer.data(), size});
        if (parsed.status == drogonx::http::ResponseParseStatus::complete)
            return parsed.response.status_code == 200 &&
                   parsed.response.body == "ok";
        if (parsed.status != drogonx::http::ResponseParseStatus::need_more ||
            size == buffer.size())
            return false;

        const auto received = ::recv(fd, buffer.data() + size,
                                     buffer.size() - size, 0);
        if (received > 0) {
            size += static_cast<std::size_t>(received);
            continue;
        }
        if (received < 0 && errno == EINTR)
            continue;
        return false;
    }
}

[[nodiscard]] bool parse_size(std::string_view value, std::size_t &result) noexcept
{
    if (value.empty())
        return false;
    const auto parsed = std::from_chars(
        value.data(), value.data() + value.size(), result);
    return parsed.ec == std::errc{} &&
           parsed.ptr == value.data() + value.size() &&
           result != 0;
}

} // namespace

int main(int argc, char **argv)
{
    std::size_t thread_count = 4;
    std::size_t requests_per_thread = 10000;

    for (int i = 1; i < argc; ++i) {
        const std::string_view argument{argv[i]};
        if (argument == "--threads" && i + 1 < argc) {
            if (!parse_size(argv[++i], thread_count) || thread_count > 256) {
                std::cerr << "Invalid --threads value (1..256).\n";
                return 2;
            }
        } else if (argument == "--requests" && i + 1 < argc) {
            if (!parse_size(argv[++i], requests_per_thread)) {
                std::cerr << "Invalid --requests value.\n";
                return 2;
            }
        } else {
            std::cerr << "Usage: drogonx_http1_bench [--threads N] [--requests N]\n";
            return 2;
        }
    }

    Server server{&benchmark_handler};
    std::uint16_t port = 0;
    try {
        port = server.start(0, "127.0.0.1");
    } catch (const std::exception &error) {
        std::cerr << "Server start failed: " << error.what() << '\n';
        return 1;
    }
    std::thread event_loop([&server] { server.run(); });

    std::atomic<std::uint64_t> completed{0};
    std::atomic<std::uint64_t> errors{0};
    std::vector<std::thread> clients;
    clients.reserve(thread_count);

    constexpr std::string_view keep_alive_request =
        "GET /bench HTTP/1.1\r\nHost: 127.0.0.1\r\n"
        "Connection: keep-alive\r\n\r\n";
    constexpr std::string_view close_request =
        "GET /bench HTTP/1.1\r\nHost: 127.0.0.1\r\n"
        "Connection: close\r\n\r\n";

    const auto begin = std::chrono::steady_clock::now();
    for (std::size_t thread_index = 0; thread_index < thread_count; ++thread_index) {
        clients.emplace_back([&, thread_index] {
            (void)thread_index;
            const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
            if (fd < 0) {
                errors.fetch_add(requests_per_thread, std::memory_order_relaxed);
                return;
            }

            int no_delay = 1;
            (void)::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY,
                               &no_delay, sizeof(no_delay));
            timeval timeout{10, 0};
            (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO,
                               &timeout, sizeof(timeout));
            (void)::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO,
                               &timeout, sizeof(timeout));

            sockaddr_in endpoint{};
            endpoint.sin_family = AF_INET;
            endpoint.sin_port = htons(port);
            endpoint.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            if (::connect(fd, reinterpret_cast<const sockaddr *>(&endpoint),
                          sizeof(endpoint)) != 0) {
                errors.fetch_add(requests_per_thread, std::memory_order_relaxed);
                ::close(fd);
                return;
            }

            std::array<char, 4096> response{};
            std::uint64_t local_completed = 0;
            for (std::size_t i = 0; i < requests_per_thread; ++i) {
                const auto request = i + 1 == requests_per_thread
                                         ? close_request : keep_alive_request;
                if (!send_all(fd, request) ||
                    !receive_one_response(fd, response)) {
                    errors.fetch_add(requests_per_thread - i,
                                     std::memory_order_relaxed);
                    break;
                }
                ++local_completed;
            }
            completed.fetch_add(local_completed, std::memory_order_relaxed);
            ::close(fd);
        });
    }

    for (auto &client : clients)
        client.join();
    const auto end = std::chrono::steady_clock::now();

    server.request_stop();
    event_loop.join();

    const double elapsed =
        std::chrono::duration<double>(end - begin).count();
    const std::uint64_t total = completed.load(std::memory_order_relaxed);
    const std::uint64_t failed = errors.load(std::memory_order_relaxed);

    std::cout << std::fixed << std::setprecision(3)
              << "DrogonX HTTP/1 Keep-Alive benchmark\n"
              << "threads: " << thread_count << '\n'
              << "requests_per_thread: " << requests_per_thread << '\n'
              << "completed_requests: " << total << '\n'
              << "failed_requests: " << failed << '\n'
              << "elapsed_seconds: " << elapsed << '\n'
              << std::setprecision(2)
              << "requests_per_second: "
              << (elapsed > 0.0 ? static_cast<double>(total) / elapsed : 0.0)
              << '\n';

    return failed == 0 ? 0 : 1;
}

#else
int main() { return 77; }
#endif
