#if defined(__linux__)

#include <drogonx/http/http1_server.hpp>
#include <drogonx/http/http1_server_group.hpp>
#include <drogonx/http/response_writer.hpp>
#include <drogonx/http/response_parser.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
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
#include <memory>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using Server = drogonx::http::Http1Server<256, 16 * 1024, 4096, 32, 2048>;
using ServerGroup = drogonx::http::Http1ServerGroup<256, 16 * 1024, 4096, 32, 2048>;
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
    std::size_t worker_count = 1;
    std::size_t requests_per_thread = 10000;

    for (int i = 1; i < argc; ++i) {
        const std::string_view argument{argv[i]};
        if (argument == "--threads" && i + 1 < argc) {
            if (!parse_size(argv[++i], thread_count) || thread_count > 256) {
                std::cerr << "Invalid --threads value (1..256).\n";
                return 2;
            }
        } else if (argument == "--workers" && i + 1 < argc) {
            if (!parse_size(argv[++i], worker_count) || worker_count > 256) {
                std::cerr << "Invalid --workers value (1..256).\n";
                return 2;
            }
        } else if (argument == "--requests" && i + 1 < argc) {
            if (!parse_size(argv[++i], requests_per_thread)) {
                std::cerr << "Invalid --requests value.\n";
                return 2;
            }
        } else {
            std::cerr << "Usage: drogonx_http1_bench [--threads N] [--workers N] [--requests N]\n";
            return 2;
        }
    }

    constexpr std::size_t max_total_samples = 10'000'000;
    if (requests_per_thread > max_total_samples / thread_count) {
        std::cerr << "Total request samples are capped at "
                  << max_total_samples << ".\n";
        return 2;
    }

    std::unique_ptr<Server> single_server;
    std::unique_ptr<ServerGroup> server_group;
    std::thread event_loop;
    std::uint16_t port = 0;
    try {
        if (worker_count == 1) {
            single_server = std::make_unique<Server>(&benchmark_handler);
            port = single_server->start(0, "127.0.0.1");
            event_loop = std::thread([&server = *single_server] { server.run(); });
        } else {
            server_group = std::make_unique<ServerGroup>(
                &benchmark_handler, nullptr, worker_count);
            port = server_group->start(0, "127.0.0.1");
        }
    } catch (const std::exception &error) {
        std::cerr << "Server start failed: " << error.what() << '\n';
        return 1;
    }

    std::atomic<std::uint64_t> completed{0};
    std::atomic<std::uint64_t> errors{0};
    std::vector<std::thread> clients;
    clients.reserve(thread_count);
    std::vector<std::vector<std::uint64_t>> latency_samples(thread_count);
    for (auto &samples : latency_samples)
        samples.reserve(requests_per_thread);

    constexpr std::string_view keep_alive_request =
        "GET /bench HTTP/1.1\r\nHost: 127.0.0.1\r\n"
        "Connection: keep-alive\r\n\r\n";
    constexpr std::string_view close_request =
        "GET /bench HTTP/1.1\r\nHost: 127.0.0.1\r\n"
        "Connection: close\r\n\r\n";

    std::atomic<std::size_t> ready_clients{0};
    std::atomic<bool> start_clients{false};
    for (std::size_t thread_index = 0; thread_index < thread_count; ++thread_index) {
        clients.emplace_back([&, thread_index] {
            (void)thread_index;
            ready_clients.fetch_add(1, std::memory_order_release);
            ready_clients.notify_one();
            start_clients.wait(false, std::memory_order_acquire);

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
            auto &samples = latency_samples[thread_index];
            std::uint64_t local_completed = 0;
            for (std::size_t i = 0; i < requests_per_thread; ++i) {
                const auto request = i + 1 == requests_per_thread
                                         ? close_request : keep_alive_request;
                const auto request_begin = std::chrono::steady_clock::now();
                if (!send_all(fd, request) ||
                    !receive_one_response(fd, response)) {
                    errors.fetch_add(requests_per_thread - i,
                                     std::memory_order_relaxed);
                    break;
                }
                const auto latency = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - request_begin).count();
                samples.push_back(static_cast<std::uint64_t>(latency));
                ++local_completed;
            }
            completed.fetch_add(local_completed, std::memory_order_relaxed);
            ::close(fd);
        });
    }

    // Start timing only after every client thread exists and is parked at
    // the barrier. Thread creation/scheduling setup is excluded; connect and
    // request/response work remain inside the measured interval.
    for (;;) {
        const auto ready = ready_clients.load(std::memory_order_acquire);
        if (ready == thread_count)
            break;
        ready_clients.wait(ready, std::memory_order_relaxed);
    }
    const auto begin = std::chrono::steady_clock::now();
    start_clients.store(true, std::memory_order_release);
    start_clients.notify_all();

    for (auto &client : clients)
        client.join();
    const auto end = std::chrono::steady_clock::now();

    if (server_group) {
        server_group->stop();
    } else {
        single_server->request_stop();
        event_loop.join();
    }

    const double elapsed =
        std::chrono::duration<double>(end - begin).count();
    const std::uint64_t total = completed.load(std::memory_order_relaxed);
    const std::uint64_t failed = errors.load(std::memory_order_relaxed);

    std::vector<std::uint64_t> all_latencies;
    all_latencies.reserve(static_cast<std::size_t>(total));
    for (const auto &samples : latency_samples)
        all_latencies.insert(all_latencies.end(), samples.begin(), samples.end());
    std::sort(all_latencies.begin(), all_latencies.end());
    const auto percentile_us = [&all_latencies](double quantile) noexcept {
        if (all_latencies.empty())
            return 0.0;
        const auto index = static_cast<std::size_t>(
            quantile * static_cast<double>(all_latencies.size() - 1));
        return static_cast<double>(all_latencies[index]) / 1000.0;
    };

    std::cout << std::fixed << std::setprecision(3)
              << "DrogonX HTTP/1 Keep-Alive benchmark\n"
              << "client_threads: " << thread_count << '\n'
              << "server_workers: " << worker_count << '\n'
              << "requests_per_thread: " << requests_per_thread << '\n'
              << "completed_requests: " << total << '\n'
              << "failed_requests: " << failed << '\n'
              << "elapsed_seconds: " << elapsed << '\n'
              << std::setprecision(2)
              << "requests_per_second: "
              << (elapsed > 0.0 ? static_cast<double>(total) / elapsed : 0.0)
              << '\n'
              << std::setprecision(2)
              << "latency_p50_us: " << percentile_us(0.50) << '\n'
              << "latency_p95_us: " << percentile_us(0.95) << '\n'
              << "latency_p99_us: " << percentile_us(0.99) << '\n';

    return failed == 0 ? 0 : 1;
}

#else
int main() { return 77; }
#endif
