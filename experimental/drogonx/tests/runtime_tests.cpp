#include <drogonx/runtime/bounded_spsc_queue.hpp>
#include <drogonx/runtime/bounded_mpmc_queue.hpp>
#include <drogonx/runtime/bounded_worker_pool.hpp>
#include <drogonx/runtime/cpu_topology.hpp>
#include <drogonx/runtime/fixed_buffer_resource.hpp>
#include <drogonx/runtime/pinned_worker.hpp>
#include <drogonx/runtime/pinned_scheduler.hpp>
#include <drogonx/http/request_parser.hpp>
#include <drogonx/http/response_parser.hpp>
#include <drogonx/http/request_writer.hpp>
#include <drogonx/http/http1_client.hpp>
#include <drogonx/http/http1_client_pool.hpp>
#include <drogonx/http/connection_state.hpp>
#include <drogonx/http/http1_server.hpp>
#include <drogonx/http/http1_server_group.hpp>
#include <drogonx/http/http_router.hpp>
#include <drogonx/runtime/timer_queue.hpp>
#include <drogonx/runtime/numa_topology.hpp>
#include <drogonx/http/response_writer.hpp>
#include <drogonx/http/chunked_decoder.hpp>
#include <drogonx/net/radix_router.hpp>
#include <drogonx/net/epoll_reactor.hpp>
#include <drogonx/net/io_uring.hpp>
#include <drogonx/ws/frame_parser.hpp>
#include <drogonx/ws/websocket_session.hpp>
#include <drogonx/ws/websocket_handshake.hpp>
#include <drogonx/db/connection_pool.hpp>
#include <drogonx/db/sqlite_connection.hpp>
#include <drogonx/db/postgres_connection.hpp>
#include <drogonx/net/tls.hpp>
#include <drogonx/json/simdjson_adapter.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#if defined(__linux__)
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/time.h>
#include <poll.h>
#include <unistd.h>
#endif
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <initializer_list>
#include <iostream>
#if defined(DROGONX_HAS_OPENSSL) && defined(__linux__)
#include <openssl/evp.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#endif
#include <memory_resource>
#include <new>
#include <span>
#include <string_view>
#include <stdexcept>
#include <system_error>
#include <thread>

namespace
{
void require(bool condition, const char *message)
{
    if (!condition)
    {
        std::cerr << "FAILED: " << message << '\n';
        std::exit(EXIT_FAILURE);
    }
}

void test_queue_empty_full_and_order()
{
    drogonx::runtime::BoundedSpscQueue<std::uint32_t, 4> queue;
    std::uint32_t value = 0;
    require(!queue.try_pop(value), "new queue must be empty");
    for (std::uint32_t item : {10U, 20U, 30U, 40U})
        require(queue.try_push(item), "push into available slot");
    require(!queue.try_push(50U), "full queue must reject push");
    for (std::uint32_t expected : {10U, 20U, 30U, 40U})
    {
        require(queue.try_pop(value), "pop from non-empty queue");
        require(value == expected, "FIFO ordering");
    }
    require(!queue.try_pop(value), "queue must be empty after draining");
}

void test_queue_wraparound()
{
    drogonx::runtime::BoundedSpscQueue<std::uint64_t, 8> queue;
    for (std::uint64_t round = 0; round < 1000; ++round)
    {
        require(queue.try_push(round), "wraparound push");
        std::uint64_t value = 0;
        require(queue.try_pop(value), "wraparound pop");
        require(value == round, "wraparound preserves order");
    }
}

void test_queue_two_threads()
{
    constexpr std::uint64_t count = 1'000'000;
    drogonx::runtime::BoundedSpscQueue<std::uint64_t, 1024> queue;
    std::atomic<bool> failed{false};
    std::thread producer([&] {
        for (std::uint64_t i = 0; i < count && !failed.load(std::memory_order_relaxed);)
            if (queue.try_push(i))
                ++i;
    });
    std::thread consumer([&] {
        for (std::uint64_t expected = 0;
             expected < count && !failed.load(std::memory_order_relaxed);)
        {
            std::uint64_t value = 0;
            if (!queue.try_pop(value))
                continue;
            if (value != expected)
            {
                failed.store(true, std::memory_order_relaxed);
                return;
            }
            ++expected;
        }
    });
    producer.join();
    consumer.join();
    require(!failed.load(std::memory_order_relaxed),
            "concurrent SPSC transfer preserves values");
}

void test_fixed_buffer_resource()
{
    alignas(64) std::array<std::byte, 256> storage{};
    drogonx::runtime::FixedBufferResource resource{std::span<std::byte>{storage}};
    void *first = resource.allocate(13, 32);
    require(reinterpret_cast<std::uintptr_t>(first) % 32 == 0,
            "PMR allocation must satisfy requested alignment");
    const auto used = resource.used_bytes();
    require(used >= 13 && used <= storage.size(),
            "resource accounts for allocation and padding");
    resource.deallocate(first, 13, 32);
    require(resource.used_bytes() == used,
            "deallocate does not reclaim monotonic storage");

    void *zero_sized = resource.allocate(0, alignof(std::max_align_t));
    require(zero_sized != first, "zero-sized allocation receives distinct storage");
    resource.reset();
    require(resource.used_bytes() == 0, "reset reclaims the entire arena");

    std::array<std::byte, 16> small_storage{};
    drogonx::runtime::FixedBufferResource small_resource{
        std::span<std::byte>{small_storage}};
    (void)small_resource.allocate(12, alignof(std::max_align_t));
    bool exhausted = false;
    try
    {
        (void)small_resource.allocate(8, alignof(std::max_align_t));
    }
    catch (const std::bad_alloc &)
    {
        exhausted = true;
    }
    require(exhausted, "bounded resource must fail instead of growing");
}

void test_cpu_discovery()
{
    const auto cpus = drogonx::runtime::available_cpus();
#if defined(__linux__) || defined(_WIN32)
    require(!cpus.empty(), "OS affinity mask should expose at least one CPU");
#endif
    for (std::size_t i = 1; i < cpus.size(); ++i)
        require(cpus[i - 1] < cpus[i], "CPU IDs must be unique and sorted");
}

void increment_task(void *context) noexcept
{
    static_cast<std::atomic<std::uint64_t> *>(context)->fetch_add(
        1, std::memory_order_relaxed);
}

void test_pinned_worker()
{
    const auto cpus = drogonx::runtime::available_cpus();
    require(!cpus.empty(), "worker test requires at least one available CPU");
    constexpr std::uint64_t task_count = 10000;
    std::atomic<std::uint64_t> completed{0};
    drogonx::runtime::PinnedWorker<64> worker{cpus.front()};

    for (std::uint64_t i = 0; i < task_count;)
    {
        if (worker.submit({&increment_task, &completed}))
            ++i;
        else
            std::this_thread::yield();
    }

    while (completed.load(std::memory_order_acquire) != task_count)
        std::this_thread::yield();

    worker.stop();
    require(completed.load(std::memory_order_relaxed) == task_count,
            "pinned worker executes every accepted task");
    require(worker.affinity_result().status != drogonx::runtime::AffinityStatus::invalid_cpu,
            "worker CPU must belong to the process affinity mask");
}


void test_pinned_scheduler()
{
    const auto cpus = drogonx::runtime::available_cpus();
    require(!cpus.empty(), "scheduler test requires at least one available CPU");
    const std::size_t worker_count = cpus.size() < 4 ? cpus.size() : 4;
    std::atomic<std::uint64_t> completed{0};
    {
        drogonx::runtime::PinnedScheduler<64> scheduler{
            std::span<const drogonx::runtime::CpuId>{cpus.data(), worker_count}};
        require(scheduler.worker_count() == worker_count,
                "scheduler creates one worker for each selected CPU");
        constexpr std::uint64_t task_count = 50000;
        for (std::uint64_t i = 0; i < task_count;)
        {
            if (scheduler.submit({&increment_task, &completed}))
                ++i;
            else
                std::this_thread::yield();
        }
        while (completed.load(std::memory_order_acquire) != task_count)
            std::this_thread::yield();
        scheduler.stop();
        require(!scheduler.submit({&increment_task, &completed}),
                "stopped scheduler rejects new tasks");
    }
    require(completed.load(std::memory_order_relaxed) == 50000,
            "scheduler executes every accepted task");
}

void test_http_request_parser()
{
    using drogonx::http::ParseStatus;
    constexpr std::string_view wire =
        "POST /v1/items HTTP/1.1\r\n"
        "Host: example.test\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: 8\r\n"
        "\r\n"
        "{\"ok\":1}NEXT";

    const auto parsed = drogonx::http::parse_request(wire);
    require(parsed.status == ParseStatus::complete, "valid HTTP request parses");
    require(parsed.request.method == "POST", "HTTP method view");
    require(parsed.request.target == "/v1/items", "HTTP target view");
    require(parsed.request.version == "HTTP/1.1", "HTTP version view");
    require(parsed.request.header("host") == "example.test",
            "header lookup is case-insensitive");
    require(parsed.request.body == "{\"ok\":1}", "body view respects content length");
    require(parsed.request.consumed_bytes == wire.size() - 4,
            "parser reports exact first-request boundary for pipelined bytes");

    constexpr char bad_target_wire[] =
        "GET /bad\x01path HTTP/1.1\r\nHost: x\r\n\r\n";
    const auto bad_target = drogonx::http::parse_request(
        std::string_view{bad_target_wire, sizeof(bad_target_wire) - 1});
    require(bad_target.status == ParseStatus::malformed,
            "request parser rejects non-whitespace control characters in target");

    const auto partial_head = drogonx::http::parse_request(
        "GET / HTTP/1.1\r\nHost: example.test\r\n");
    require(partial_head.status == ParseStatus::need_more,
            "incomplete header requests more input");

    const auto partial_body = drogonx::http::parse_request(
        "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 4\r\n\r\nxy");
    require(partial_body.status == ParseStatus::need_more,
            "incomplete body requests more input");

    const auto duplicate_length = drogonx::http::parse_request(
        "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 1\r\n"
        "Content-Length: 1\r\n\r\nx");
    require(duplicate_length.status == ParseStatus::malformed,
            "duplicate content length is rejected");

    const auto chunked = drogonx::http::parse_request(
        "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n");
    require(chunked.status == ParseStatus::chunked_body,
            "chunked transfer coding is handed to the bounded connection decoder");

    const auto unsupported_transfer = drogonx::http::parse_request(
        "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: gzip\r\n\r\n");
    require(unsupported_transfer.status == ParseStatus::unsupported_transfer_encoding,
            "unsupported transfer codings are rejected");

    const auto conflicting_framing = drogonx::http::parse_request(
        "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 4\r\n"
        "Transfer-Encoding: chunked\r\n\r\n");
    require(conflicting_framing.status == ParseStatus::malformed,
            "Content-Length and Transfer-Encoding cannot be combined");

    const auto too_many = drogonx::http::parse_request<1>(
        "GET / HTTP/1.1\r\nHost: x\r\nX-Test: y\r\n\r\n");
    require(too_many.status == ParseStatus::too_many_headers,
            "header count is bounded");

    const auto too_large_body = drogonx::http::parse_request<64, 1024, 3>(
        "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 4\r\n\r\nabcd");
    require(too_large_body.status == ParseStatus::body_too_large,
            "body size is bounded before exposing a view");

    const auto no_host = drogonx::http::parse_request(
        "GET / HTTP/1.1\r\n\r\n");
    require(no_host.status == ParseStatus::malformed,
            "HTTP/1.1 requires exactly one non-empty Host header");

    const auto http10_without_headers = drogonx::http::parse_request(
        "GET /legacy HTTP/1.0\r\n\r\n");
    require(http10_without_headers.status == ParseStatus::complete &&
            http10_without_headers.request.target == "/legacy",
            "HTTP/1.0 request may omit all headers");

    const auto too_large_header = drogonx::http::parse_request<64, 16>(
        "GET / HTTP/1.1\r\nHost: example.test\r\n\r\n");
    require(too_large_header.status == ParseStatus::header_too_large,
            "header byte limit is enforced");
}


void route_callback(void *context) noexcept
{
    static_cast<std::atomic<unsigned> *>(context)->fetch_add(1, std::memory_order_relaxed);
}

void test_response_writer()
{
    std::array<char, 256> storage{};
    drogonx::http::ResponseWriter writer{std::span<char>{storage}};
    const std::array<drogonx::http::ResponseHeaderView, 1> headers{{
        {"Content-Type", "text/plain"}}};
    require(writer.write(200, "OK", headers, "hi") ==
                drogonx::http::WriteStatus::complete,
            "response writer emits a complete response");
    const std::string_view response{writer.bytes().data(), writer.size()};
    require(response.find("Content-Length: 2\r\n") != std::string_view::npos,
            "response writer derives exact content length");
    require(response.ends_with("hi"), "response body is appended after headers");

    const std::array<drogonx::http::ResponseHeaderView, 1> bad_headers{{
        {"X-Test", "safe\r\nInjected: yes"}}};
    require(writer.write(200, "OK", bad_headers, "") ==
                drogonx::http::WriteStatus::invalid_header,
            "response writer rejects header injection");

    const std::array<drogonx::http::ResponseHeaderView, 1> control_headers{{
        {"X-Test", std::string_view{"bad\x01value", 9}}}};
    require(writer.write(200, "OK", control_headers, "") ==
                drogonx::http::WriteStatus::invalid_header,
            "response writer rejects non-tab control bytes");


    std::array<char, 4> tiny{};
    drogonx::http::ResponseWriter short_writer{std::span<char>{tiny}};
    require(short_writer.write(200, "OK", {}, "") ==
                drogonx::http::WriteStatus::output_too_small,
            "response writer rejects insufficient output storage");
}

void test_chunked_decoder()
{
    constexpr std::string_view wire =
        "4\r\nWiki\r\n5\r\npedia\r\n0\r\nX-Trace: yes\r\n\r\nNEXT";
    std::array<std::byte, 32> output{};
    const auto decoded = drogonx::http::decode_chunked(wire, output, 32);
    require(decoded.status == drogonx::http::ChunkedStatus::complete,
            "chunked body decodes");
    require(decoded.decoded_bytes == 9, "chunked decoded byte count");
    const std::string_view body{reinterpret_cast<const char *>(output.data()),
                                decoded.decoded_bytes};
    require(body == "Wikipedia", "chunk data is concatenated in order");
    require(decoded.consumed_bytes == wire.size() - 4,
            "chunk decoder preserves pipelined bytes");

    const auto forbidden = drogonx::http::decode_chunked(
        "0\r\nContent-Length: 3\r\n\r\n", output, 32);
    require(forbidden.status == drogonx::http::ChunkedStatus::forbidden_trailer,
            "framing headers are rejected in trailers");

    std::array<std::byte, 4> short_output{};
    const auto too_large = drogonx::http::decode_chunked(
        "5\r\n12345\r\n0\r\n\r\n", short_output, 4);
    require(too_large.status == drogonx::http::ChunkedStatus::body_too_large,
            "chunked body limit is enforced");
}

void test_radix_router()
{
    drogonx::net::RadixRouter router;
    std::atomic<unsigned> called{0};
    require(router.add("GET", "/health", &route_callback, &called),
            "register route in radix trie");
    require(!router.add("GET", "/health", &route_callback, &called),
            "duplicate route registration is rejected");
    require(router.add("POST", "/health", &route_callback, &called),
            "same path supports a distinct method");
    require(router.route_count() == 2, "router tracks unique routes");
    auto match = router.find("GET", "/health");
    require(static_cast<bool>(match), "router finds exact method and path");
    match.handler(match.context);
    require(called.load(std::memory_order_relaxed) == 1,
            "router returns handler and opaque context");
    require(!router.find("DELETE", "/health"),
            "router rejects method mismatch");
    require(!router.find("GET", "/health/"),
            "router uses exact path matching");
}

void test_websocket_frame_parser()
{
    using drogonx::ws::FrameStatus;
    std::array<std::byte, 8> masked{
        std::byte{0x81}, std::byte{0x82},
        std::byte{0x01}, std::byte{0x02}, std::byte{0x03}, std::byte{0x04},
        static_cast<std::byte>('h' ^ 0x01), static_cast<std::byte>('i' ^ 0x02)};
    const auto parsed = drogonx::ws::parse_frame(
        std::span<const std::byte>{masked}, true, 125);
    require(parsed.status == FrameStatus::complete,
            "masked WebSocket text frame parses");
    require(parsed.frame.opcode == 1 && parsed.frame.final,
            "WebSocket opcode and FIN are exposed");
    std::array<std::byte, 8> decoded{};
    require(drogonx::ws::copy_payload(parsed.frame, decoded) == FrameStatus::complete,
            "WebSocket masked payload decodes");
    require(decoded[0] == static_cast<std::byte>('h') &&
            decoded[1] == static_cast<std::byte>('i'),
            "WebSocket masking key is applied");

    require(drogonx::ws::parse_frame(
                std::span<const std::byte>{masked}, false, 125).status ==
                FrameStatus::mask_policy_violation,
            "WebSocket mask direction is enforced");

    const std::array<std::byte, 2> invalid_rsv{std::byte{0xC1}, std::byte{0x00}};
    require(drogonx::ws::parse_frame(
                std::span<const std::byte>{invalid_rsv}, false, 125).status ==
                FrameStatus::malformed,
            "reserved WebSocket bits are rejected");
}

void test_connection_pool()
{
    drogonx::db::ConnectionPool<int> pool{1, [](std::size_t index) {
        return static_cast<int>(index + 41);
    }};
    auto lease = pool.acquire();
    require(static_cast<bool>(lease) && *lease == 41,
            "connection pool returns a valid lease");
    require(pool.available() == 0, "leased connection is not available");
    auto timed_out = pool.acquire_for(std::chrono::milliseconds{1});
    require(!timed_out, "bounded pool acquisition times out");

    lease = decltype(lease){};
    require(pool.available() == 1, "released connection returns to the pool");
    auto second = pool.acquire();
    require(static_cast<bool>(second), "returned connection can be leased again");
    pool.close();
    auto closed = pool.acquire_for(std::chrono::milliseconds{1});
    require(!closed, "closed pool refuses new leases");
}

#if defined(__linux__)
void test_epoll_reactor()
{
    drogonx::net::EpollReactor reactor;
    reactor.wake();
    require(reactor.run_once(std::chrono::milliseconds{100}) == 0,
            "eventfd wake is consumed without a fake socket callback");
}
#endif



void test_http_connection_state()
{
    using Connection = drogonx::http::Http1Connection<1024, 128, 8, 256>;
    Connection connection;
    constexpr std::string_view pipelined =
        "GET /one HTTP/1.1\r\nHost: x\r\n\r\n"
        "GET /two HTTP/1.1\r\nHost: x\r\n\r\n";
    const auto status = connection.feed(
        std::span<const char>{pipelined.data(), pipelined.size()});
    require(status == drogonx::http::ConnectionStatus::request_ready,
            "connection state recognizes first pipelined request");
    require(connection.request() != nullptr &&
            connection.request()->target == "/one",
            "connection exposes the first parsed request");

    constexpr std::string_view response =
        "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nOK";
    require(connection.begin_response(
                std::span<const char>{response.data(), response.size()}),
            "connection accepts a bounded response");
    require(connection.pending_output().size() == response.size(),
            "connection exposes pending output");
    require(!connection.consume_output(5),
            "partial socket write keeps response pending");
    const auto remaining = connection.pending_output();
    require(connection.consume_output(remaining.size()),
            "final socket write drains response");
    require(connection.complete_response() ==
                drogonx::http::ConnectionStatus::request_ready,
            "connection advances to next pipelined request");
    require(connection.request() != nullptr &&
            connection.request()->target == "/two",
            "connection preserves second pipelined request");

    Connection chunked_connection;
    constexpr std::string_view chunked_and_pipelined =
        "POST /upload HTTP/1.1\r\nHost: x\r\n"
        "Transfer-Encoding: chunked\r\n\r\n"
        "4\r\nWiki\r\n0\r\n\r\n"
        "GET /after HTTP/1.1\r\nHost: x\r\n\r\n";
    const auto chunked_status = chunked_connection.feed(
        std::span<const char>{chunked_and_pipelined.data(),
                              chunked_and_pipelined.size()});
    require(chunked_status == drogonx::http::ConnectionStatus::request_ready,
            "connection fully decodes a chunked request");
    require(chunked_connection.request() != nullptr &&
            chunked_connection.request()->target == "/upload" &&
            chunked_connection.request()->body == "Wiki",
            "connection exposes the decoded chunked body");
    const std::size_t chunked_request_bytes =
        chunked_connection.request()->consumed_bytes;
    require(chunked_request_bytes < chunked_and_pipelined.size(),
            "chunked request reports exact pipeline boundary");
    require(chunked_connection.begin_response(
                std::span<const char>{response.data(), response.size()}),
            "connection queues response to a chunked request");
    require(chunked_connection.consume_output(response.size()),
            "chunked request response drains");
    require(chunked_connection.complete_response() ==
                drogonx::http::ConnectionStatus::request_ready,
            "connection advances after chunked request");
    require(chunked_connection.request() != nullptr &&
            chunked_connection.request()->target == "/after",
            "chunked decoder preserves following pipelined request");

    Connection incremental_chunked;
    constexpr std::string_view partial_chunked =
        "POST /stream HTTP/1.1\r\nHost: x\r\n"
        "Transfer-Encoding: chunked\r\n\r\n"
        "4\r\nWi";
    require(incremental_chunked.feed(
                std::span<const char>{partial_chunked.data(), partial_chunked.size()}) ==
                drogonx::http::ConnectionStatus::need_more,
            "incomplete chunked body waits for more network input");
    constexpr std::string_view chunked_remainder = "ki\r\n0\r\n\r\n";
    require(incremental_chunked.feed(
                std::span<const char>{chunked_remainder.data(), chunked_remainder.size()}) ==
                drogonx::http::ConnectionStatus::request_ready,
            "incremental chunked request completes after additional input");
    require(incremental_chunked.request()->body == "Wiki",
            "incremental chunk decoder preserves complete message body");
}

void timer_callback(void *context) noexcept
{
    static_cast<std::atomic<unsigned> *>(context)->fetch_add(1, std::memory_order_relaxed);
}

void test_timer_queue()
{
    using Queue = drogonx::runtime::TimerQueue<2>;
    const auto now = Queue::Clock::now();
    std::atomic<unsigned> fired{0};
    Queue timers;
    const auto first = timers.schedule(now + std::chrono::seconds{1},
                                       &timer_callback, &fired);
    const auto second = timers.schedule(now + std::chrono::seconds{2},
                                        &timer_callback, &fired);
    require(static_cast<bool>(first) && static_cast<bool>(second),
            "timer queue accepts timers up to fixed capacity");
    require(!timers.schedule(now, &timer_callback, &fired),
            "full timer queue rejects additional timers");
    require(timers.cancel(first), "timer queue cancels an existing timer");
    require(!timers.cancel(first), "cancelled timer cannot be cancelled twice");
    require(timers.next_deadline() == now + std::chrono::seconds{2},
            "timer heap exposes earliest remaining deadline");
    require(timers.run_expired(now + std::chrono::seconds{3}) == 1,
            "timer queue fires only expired live timers");
    require(fired.load(std::memory_order_relaxed) == 1 && timers.size() == 0,
            "timer callback runs exactly once");
}



void test_numa_topology_and_arena()
{
    const auto parsed = drogonx::runtime::parse_cpu_list("0-2,4,7-8");
    require(parsed.size() == 6 && parsed[0] == 0 && parsed[1] == 1 &&
            parsed[2] == 2 && parsed[3] == 4 && parsed[4] == 7 && parsed[5] == 8,
            "NUMA cpulist parser expands ranges and lists");
    require(drogonx::runtime::parse_cpu_list("0-3,").empty(),
            "NUMA cpulist parser rejects trailing separators");
    require(drogonx::runtime::parse_cpu_list("3-1").empty(),
            "NUMA cpulist parser rejects inverted ranges");

#if defined(__linux__)
    const auto nodes = drogonx::runtime::discover_numa_topology();
    for (std::size_t i = 1; i < nodes.size(); ++i)
        require(nodes[i - 1].id < nodes[i].id, "NUMA nodes are sorted and unique");

    drogonx::runtime::NumaArena arena{8192};
    void *allocation = arena.allocate(73, 64);
    require(reinterpret_cast<std::uintptr_t>(allocation) % 64 == 0,
            "mmap-backed NUMA arena honors alignment");
    require(arena.used_bytes() >= 73 && arena.used_bytes() <= arena.capacity(),
            "NUMA arena tracks bounded usage");
    arena.reset();
    require(arena.used_bytes() == 0, "NUMA arena reset releases its monotonic region");

    if (!nodes.empty()) {
        drogonx::runtime::NumaArena bound_or_fallback{
            8192, nodes.front().id, drogonx::runtime::NumaBindPolicy::best_effort};
        require(bound_or_fallback.binding_status() ==
                    drogonx::runtime::NumaBindingStatus::bound ||
                bound_or_fallback.binding_status() ==
                    drogonx::runtime::NumaBindingStatus::best_effort_fallback,
                "NUMA binding result is explicit");
    }
#endif
}



#if defined(__linux__)
bool echo_http_handler(void *, const drogonx::http::RequestView<16, 2048, 6144> &request,
                       std::span<char> output, std::size_t &response_size,
                       bool keep_alive) noexcept
{
    drogonx::http::ResponseWriter writer{output};
    const auto status = writer.write(200, "OK", {}, request.target, keep_alive);
    if (status != drogonx::http::WriteStatus::complete)
        return false;
    response_size = writer.size();
    return true;
}

struct GracefulHandlerContext {
    std::atomic<bool> entered{false};
    std::atomic<bool> release{false};
};

bool delayed_graceful_handler(
    void *context, const drogonx::http::RequestView<16, 2048, 6144> &request,
    std::span<char> output, std::size_t &response_size,
    bool keep_alive) noexcept
{
    auto *state = static_cast<GracefulHandlerContext *>(context);
    state->entered.store(true, std::memory_order_release);
    state->entered.notify_all();
    while (!state->release.load(std::memory_order_acquire))
        state->release.wait(false, std::memory_order_relaxed);

    drogonx::http::ResponseWriter writer{output};
    if (writer.write(200, "OK", {}, request.target, keep_alive) !=
        drogonx::http::WriteStatus::complete)
        return false;
    response_size = writer.size();
    return true;
}

bool routed_hello_handler(
    void *, const drogonx::http::RequestView<16, 2048, 6144> &request,
    std::span<char> output, std::size_t &response_size,
    bool keep_alive) noexcept
{
    if (request.method != "GET")
        return false;
    drogonx::http::ResponseWriter writer{output};
    if (writer.write(200, "OK", {}, "routed", keep_alive) !=
        drogonx::http::WriteStatus::complete)
        return false;
    response_size = writer.size();
    return true;
}

void test_http_router_server_end_to_end()
{
    using Server = drogonx::http::Http1Server<8, 8192, 8192, 16, 2048>;
    using Router = drogonx::http::HttpRouter<16, 2048, 6144>;

    Router router;
    require(router.add("GET", "/hello", &routed_hello_handler),
            "HTTP router registers a route");
    require(!router.add("GET", "/hello", &routed_hello_handler),
            "HTTP router rejects duplicate method/path pairs");
    require(!router.add("BAD METHOD", "/invalid", &routed_hello_handler),
            "HTTP router rejects invalid method tokens");
    require(router.add("POST", "/hello", &routed_hello_handler),
            "HTTP router allows a second method on the same path");
    require(router.route_count() == 2, "HTTP router reports route count");

    Server server{router};
    const auto port = server.start(0, "127.0.0.1");
    std::thread loop{[&server] { server.run(); }};

    drogonx::http::Http1Client<8192, 8192, 16, 2048> client;
    const auto routed = client.perform(
        "127.0.0.1", port, "GET", "/hello?source=test",
        std::span<const drogonx::http::HeaderView>{}, {},
        std::chrono::milliseconds{3000});
    const auto *routed_response = client.response();
    const bool route_ok =
        routed == drogonx::http::ClientStatus::complete &&
        routed_response != nullptr &&
        routed_response->response.status_code == 200 &&
        routed_response->response.body == "routed";

    const auto missing = client.perform(
        "127.0.0.1", port, "GET", "/missing",
        std::span<const drogonx::http::HeaderView>{}, {},
        std::chrono::milliseconds{3000});
    const auto *missing_response = client.response();
    const bool not_found_ok =
        missing == drogonx::http::ClientStatus::complete &&
        missing_response != nullptr &&
        missing_response->response.status_code == 404 &&
        missing_response->response.body == "Not Found";

    server.request_stop();
    loop.join();
    const auto stats = server.stats();
    require(route_ok,
            "HTTP server routes query-bearing requests through the exact path router");
    require(not_found_ok, "HTTP router returns a bounded 404 for unknown paths");
    require(stats.accepted_connections == 2 && stats.requests == 2,
            "HTTP server stats count accepted connections and parsed requests");
    require(stats.closed_connections == 2 && stats.active_connections == 0,
            "HTTP server stats track connection close and active slots");
    require(stats.bytes_received > 0 && stats.bytes_sent > 0 &&
            stats.malformed_requests == 0 && stats.overload_responses == 0,
            "HTTP server stats report I/O bytes and clean request processing");
}

void test_http_server_connection_slot_reuse()
{
    using Server = drogonx::http::Http1Server<1, 8192, 8192, 16, 2048>;
    Server server{&echo_http_handler};
    const auto port = server.start(0, "127.0.0.1");
    std::thread loop{[&server] { server.run(); }};

    auto connect_client = [&]() {
        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0)
            return -1;
        sockaddr_in endpoint{};
        endpoint.sin_family = AF_INET;
        endpoint.sin_port = htons(port);
        endpoint.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (::connect(fd, reinterpret_cast<const sockaddr *>(&endpoint),
                      sizeof(endpoint)) != 0) {
            ::close(fd);
            return -1;
        }
        return fd;
    };
    auto wait_until = [](auto &&predicate) {
        for (std::size_t attempt = 0; attempt < 2000; ++attempt) {
            if (predicate())
                return true;
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        return predicate();
    };

    const int first = connect_client();
    require(first >= 0, "first client connects to one-slot server");
    require(wait_until([&] { return server.active_connections() == 1; }),
            "first client occupies the only connection slot");

    const int overflow = connect_client();
    require(overflow >= 0, "overflow client reaches the listening socket");
    require(wait_until([&] { return server.stats().rejected_connections == 1; }),
            "server rejects connections when all fixed slots are occupied");

    ::close(first);
    require(wait_until([&] { return server.active_connections() == 0; }),
            "closing a client returns its connection slot");

    const int replacement = connect_client();
    require(replacement >= 0, "replacement client connects after slot release");
    require(wait_until([&] { return server.active_connections() == 1; }),
            "server reuses a released connection slot");

    ::close(overflow);
    ::close(replacement);
    server.request_stop();
    loop.join();

    const auto stats = server.stats();
    require(stats.accepted_connections == 3 &&
            stats.rejected_connections == 1 &&
            stats.active_connections == 0,
            "connection pool counters reflect accept, reject and reuse");
}

void test_http_server_graceful_stop_drains_async_response()
{
    using Server = drogonx::http::Http1Server<8, 8192, 8192, 16, 2048>;
    GracefulHandlerContext context;
    Server server{&delayed_graceful_handler, &context};
    server.enable_async_workers(1);
    struct ReleaseOnExit {
        GracefulHandlerContext &context;
        ~ReleaseOnExit() {
            context.release.store(true, std::memory_order_release);
            context.release.notify_all();
        }
    } release_on_exit{context};
    const auto port = server.start(0, "127.0.0.1");
    std::thread loop{[&server] { server.run(); }};

    auto connect_client = [&]() {
        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0)
            return -1;
        timeval timeout{3, 0};
        (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        sockaddr_in endpoint{};
        endpoint.sin_family = AF_INET;
        endpoint.sin_port = htons(port);
        endpoint.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (::connect(fd, reinterpret_cast<const sockaddr *>(&endpoint),
                      sizeof(endpoint)) != 0) {
            ::close(fd);
            return -1;
        }
        return fd;
    };

    const int request_fd = connect_client();
    require(request_fd >= 0, "graceful shutdown request client connects");
    constexpr std::string_view request =
        "GET /drain HTTP/1.1\r\nHost: localhost\r\n"
        "Connection: keep-alive\r\n\r\n";
    std::size_t request_sent = 0;
    while (request_sent < request.size()) {
        const auto count = ::send(request_fd, request.data() + request_sent,
                                  request.size() - request_sent, MSG_NOSIGNAL);
        if (count > 0)
            request_sent += static_cast<std::size_t>(count);
        else if (count < 0 && errno == EINTR)
            continue;
        else
            break;
    }
    require(request_sent == request.size(),
            "graceful shutdown request is submitted");

    bool handler_entered = false;
    for (std::size_t attempt = 0; attempt < 3000; ++attempt) {
        if (context.entered.load(std::memory_order_acquire)) {
            handler_entered = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    require(handler_entered, "async HTTP handler starts before graceful stop");

    const int idle_fd = connect_client();
    require(idle_fd >= 0, "idle client connects during graceful shutdown test");
    bool both_active = false;
    for (std::size_t attempt = 0; attempt < 2000; ++attempt) {
        if (server.active_connections() == 2) {
            both_active = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    require(both_active, "server tracks both in-flight and idle connections");

    server.request_graceful_stop(std::chrono::milliseconds{2000});
    context.release.store(true, std::memory_order_release);
    context.release.notify_all();

    char idle_byte = 0;
    ssize_t idle_result = -1;
    do {
        idle_result = ::recv(idle_fd, &idle_byte, 1, 0);
    } while (idle_result < 0 && errno == EINTR);
    ::close(idle_fd);

    std::array<char, 4096> response_buffer{};
    std::size_t response_size = 0;
    bool peer_closed = false;
    while (response_size < response_buffer.size()) {
        const auto received = ::recv(
            request_fd, response_buffer.data() + response_size,
            response_buffer.size() - response_size, 0);
        if (received > 0) {
            response_size += static_cast<std::size_t>(received);
            continue;
        }
        if (received == 0) {
            peer_closed = true;
            break;
        }
        if (errno == EINTR)
            continue;
        break;
    }
    ::close(request_fd);
    loop.join();

    const auto parsed = drogonx::http::parse_response<16, 2048, 2048>(
        std::string_view{response_buffer.data(), response_size}, false, true);
    const auto stats = server.stats();
    require(idle_result == 0,
            "graceful shutdown closes idle connections without waiting for deadline");
    require(peer_closed &&
            parsed.status == drogonx::http::ResponseParseStatus::complete &&
            parsed.response.status_code == 200 &&
            parsed.response.body == "/drain",
            "graceful shutdown drains an in-flight async HTTP response before closing");
    require(stats.active_connections == 0 && stats.closed_connections == 2 &&
            stats.requests == 1,
            "graceful shutdown closes all slots after completing active work");
}

void test_http_server_idle_timeout()
{
    using Server = drogonx::http::Http1Server<8, 8192, 8192, 16, 2048>;
    Server server{&echo_http_handler};
    server.set_idle_timeout(std::chrono::milliseconds{100});
    const auto port = server.start(0, "127.0.0.1");
    std::thread loop{[&server] { server.run(); }};

    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    require(fd >= 0, "idle-timeout client socket opens");
    timeval timeout{3, 0};
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

    sockaddr_in endpoint{};
    endpoint.sin_family = AF_INET;
    endpoint.sin_port = htons(port);
    endpoint.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    require(::connect(fd, reinterpret_cast<const sockaddr *>(&endpoint),
                      sizeof(endpoint)) == 0,
            "idle-timeout client connects");

    char byte = 0;
    ssize_t received = -1;
    do {
        received = ::recv(fd, &byte, 1, 0);
    } while (received < 0 && errno == EINTR);

    ::close(fd);
    server.request_stop();
    loop.join();
    const auto stats = server.stats();
    require(received == 0,
            "HTTP server closes connections after configured idle timeout");
    require(server.active_connections() == 0 && stats.active_connections == 0 &&
            stats.accepted_connections == 1 && stats.closed_connections == 1,
            "idle timeout releases its slot and updates connection metrics");
}

void test_http_server_group_end_to_end()
{
    using Group = drogonx::http::Http1ServerGroup<8, 8192, 8192, 16, 2048>;
    const auto cpus = drogonx::runtime::available_cpus();
    require(!cpus.empty(), "server group test has at least one allowed CPU");
    const std::size_t worker_count = cpus.size() >= 2 ? 2 : 1;
    Group group{&echo_http_handler, nullptr, worker_count};
    require(group.worker_count() == worker_count,
            "server group creates the requested number of per-core workers");
    const auto topology = drogonx::runtime::discover_numa_topology();
    if (!topology.empty()) {
        std::vector<std::uint32_t> selected_nodes;
        for (std::size_t i = 0; i < worker_count; ++i) {
            const auto affinity = group.worker_affinity(i);
            if (affinity.numa_node &&
                std::find(selected_nodes.begin(), selected_nodes.end(),
                          *affinity.numa_node) == selected_nodes.end())
                selected_nodes.push_back(*affinity.numa_node);
        }
        const std::size_t expected_nodes =
            std::min(worker_count, topology.size());
        require(selected_nodes.size() == expected_nodes,
                "server group distributes initial workers across NUMA nodes");
    }
    const auto port = group.start(0, "127.0.0.1");

    drogonx::http::Http1Client<8192, 8192, 16, 2048> client;
    const auto status = client.perform(
        "127.0.0.1", port, "GET", "/group",
        std::span<const drogonx::http::HeaderView>{}, {},
        std::chrono::milliseconds{3000});
    const auto *response = client.response();
    const bool response_ok =
        status == drogonx::http::ClientStatus::complete &&
        response != nullptr &&
        response->response.status_code == 200 &&
        response->response.body == "/group";

    bool memory_policy_consistent = true;
    for (std::size_t i = 0; i < worker_count; ++i) {
        const auto affinity = group.worker_affinity(i);
        memory_policy_consistent = memory_policy_consistent &&
            (affinity.numa_node.has_value()
                ? affinity.memory_binding_status !=
                      drogonx::runtime::NumaBindingStatus::not_requested
                : affinity.memory_binding_status ==
                      drogonx::runtime::NumaBindingStatus::not_requested);
    }

    group.stop_gracefully(std::chrono::milliseconds{1000});
    const auto stats = group.stats();
    require(response_ok, "SO_REUSEPORT server group serves an HTTP request");
    require(stats.accepted_connections == 1 && stats.requests == 1 &&
            stats.active_connections == 0,
            "server group aggregates per-worker connection and request metrics");
    require(memory_policy_consistent,
            "each worker reports coherent NUMA node and memory binding status");
}

void test_http_server_end_to_end()
{
    using Server = drogonx::http::Http1Server<8, 8192, 8192, 16, 2048>;
    Server server{&echo_http_handler};
    server.enable_async_workers(2);
    const std::uint16_t port = server.start(0, "127.0.0.1");
    std::thread loop([&server] { server.run(); });

    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    require(fd >= 0, "HTTP test client socket opens");
    timeval timeout{3, 0};
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    sockaddr_in endpoint{};
    endpoint.sin_family = AF_INET;
    endpoint.sin_port = htons(port);
    require(::inet_pton(AF_INET, "127.0.0.1", &endpoint.sin_addr) == 1,
            "HTTP test client address parses");
    require(::connect(fd, reinterpret_cast<const sockaddr *>(&endpoint),
                      sizeof(endpoint)) == 0,
            "HTTP test client connects to epoll server");

    constexpr std::string_view requests =
        "GET /one HTTP/1.1\r\nHost: localhost\r\n\r\n"
        "GET /two HTTP/1.1\r\nHost: localhost\r\n\r\n";
    std::size_t sent = 0;
    while (sent < requests.size()) {
        const auto count = ::send(fd, requests.data() + sent, requests.size() - sent, 0);
        require(count > 0, "HTTP test client sends pipelined requests");
        sent += static_cast<std::size_t>(count);
    }

    std::array<char, 2048> response_buffer{};
    std::size_t received = 0;
    while (received < response_buffer.size()) {
        const auto count = ::recv(fd, response_buffer.data() + received,
                                  response_buffer.size() - received, 0);
        if (count <= 0) break;
        received += static_cast<std::size_t>(count);
        const std::string_view response{response_buffer.data(), received};
        if (response.find("/one") != std::string_view::npos &&
            response.find("/two") != std::string_view::npos)
            break;
    }
    const std::string_view response{response_buffer.data(), received};
    require(response.find("HTTP/1.1 200 OK") != std::string_view::npos,
            "HTTP server writes a valid status line");
    require(response.find("Content-Length: 4") != std::string_view::npos,
            "HTTP server writes exact body lengths");
    require(response.find("/one") != std::string_view::npos &&
            response.find("/two") != std::string_view::npos,
            "HTTP server handles two pipelined requests in order");
    require(response.find("Connection: keep-alive") != std::string_view::npos,
            "HTTP/1.1 persistent connections are advertised");

    ::close(fd);

    drogonx::http::Http1Client<8192, 8192, 16, 2048> client;
    const auto client_status = client.perform(
        "127.0.0.1", port, "GET", "/via-client",
        std::span<const drogonx::http::HeaderView>{}, std::string_view{},
        std::chrono::milliseconds{3000});
    require(client_status == drogonx::http::ClientStatus::complete,
            "HTTP/1 client completes a loopback request");
    const auto *client_response = client.response();
    const bool client_response_ok = client_response != nullptr &&
        client_response->response.status_code == 200 &&
        client_response->response.body == "/via-client";
    if (!client_response_ok) {
        std::cerr << "HTTP client diagnostic: bytes=" << client.response_bytes_received();
        if (client_response != nullptr) {
            const auto body = client_response->response.body;
            std::cerr << " status=" << client_response->response.status_code
                      << " reason=" << client_response->response.reason
                      << " body_size=" << body.size()
                      << " body=[" << body << "]";
        } else {
            std::cerr << " no parsed response";
        }
        std::cerr << '\n';
    }
    require(client_response_ok, "HTTP/1 client parses the server response");
    server.request_stop();
    loop.join();
    require(server.active_connections() == 0,
            "HTTP server closes active connections during graceful stop");
}

void test_http_client_keep_alive_reuses_connection()
{
    using Server = drogonx::http::Http1Server<8, 8192, 8192, 16, 2048>;
    Server server{&echo_http_handler};
    const auto port = server.start(0, "127.0.0.1");
    std::thread loop{[&server] { server.run(); }};

    drogonx::http::Http1Client<8192, 8192, 16, 2048> client;
    const auto first_status = client.perform_keep_alive(
        "127.0.0.1", port, "GET", "/persistent-one",
        std::span<const drogonx::http::HeaderView>{}, {},
        std::chrono::milliseconds{3000});
    const auto *first_response = client.response();
    const bool first_ok =
        first_status == drogonx::http::ClientStatus::complete &&
        first_response != nullptr &&
        first_response->response.status_code == 200 &&
        first_response->response.body == "/persistent-one" &&
        client.connected();

    const auto second_status = client.perform_keep_alive(
        "127.0.0.1", port, "GET", "/persistent-two",
        std::span<const drogonx::http::HeaderView>{}, {},
        std::chrono::milliseconds{3000});
    const auto *second_response = client.response();
    const bool second_ok =
        second_status == drogonx::http::ClientStatus::complete &&
        second_response != nullptr &&
        second_response->response.status_code == 200 &&
        second_response->response.body == "/persistent-two" &&
        client.connected();

    client.disconnect();
    bool server_closed = false;
    for (std::size_t attempt = 0; attempt < 2000; ++attempt) {
        if (server.active_connections() == 0) {
            server_closed = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    server.request_stop();
    loop.join();

    const auto stats = server.stats();
    require(first_ok && second_ok,
            "HTTP client sends two requests over one reusable Keep-Alive socket");
    require(server_closed && stats.accepted_connections == 1 &&
            stats.requests == 2 && stats.closed_connections == 1,
            "HTTP Keep-Alive test confirms one accepted connection for two requests");
}

void test_http_client_pool_parallel_keep_alive()
{
    using Server = drogonx::http::Http1Server<16, 8192, 8192, 16, 2048>;
    using Pool = drogonx::http::Http1ClientPool<2, 8192, 8192, 16, 2048>;
    Server server{&echo_http_handler};
    const auto port = server.start(0, "127.0.0.1");
    std::thread loop{[&server] { server.run(); }};

    bool first_ok = false;
    bool second_ok = false;
    bool capacity_ok = false;
    bool reuse_ok = false;
    bool close_semantics_ok = false;
    {
        Pool pool;
        capacity_ok = pool.capacity() == 2 && pool.available() == 2;

        auto first = pool.acquire_for(std::chrono::milliseconds{1000});
        auto second = pool.acquire_for(std::chrono::milliseconds{1000});
        capacity_ok = capacity_ok && static_cast<bool>(first) &&
                      static_cast<bool>(second) && pool.available() == 0;

        auto exhausted = pool.acquire_for(std::chrono::milliseconds{20});
        capacity_ok = capacity_ok && !exhausted && pool.available() == 0;

        std::thread first_worker(
            [lease = std::move(first), &first_ok, port]() mutable {
                const auto a = lease->perform_keep_alive(
                    "127.0.0.1", port, "GET", "/pool-a1",
                    std::span<const drogonx::http::HeaderView>{}, {},
                    std::chrono::milliseconds{3000});
                const auto *ar = lease->response();
                const bool a_ok = a == drogonx::http::ClientStatus::complete &&
                    ar != nullptr && ar->response.status_code == 200 &&
                    ar->response.body == "/pool-a1" && lease->connected();

                const auto b = lease->perform_keep_alive(
                    "127.0.0.1", port, "GET", "/pool-a2",
                    std::span<const drogonx::http::HeaderView>{}, {},
                    std::chrono::milliseconds{3000});
                const auto *br = lease->response();
                const bool b_ok = b == drogonx::http::ClientStatus::complete &&
                    br != nullptr && br->response.status_code == 200 &&
                    br->response.body == "/pool-a2" && lease->connected();
                first_ok = a_ok && b_ok;
            });

        std::thread second_worker(
            [lease = std::move(second), &second_ok, port]() mutable {
                const auto a = lease->perform_keep_alive(
                    "127.0.0.1", port, "GET", "/pool-b1",
                    std::span<const drogonx::http::HeaderView>{}, {},
                    std::chrono::milliseconds{3000});
                const auto *ar = lease->response();
                const bool a_ok = a == drogonx::http::ClientStatus::complete &&
                    ar != nullptr && ar->response.status_code == 200 &&
                    ar->response.body == "/pool-b1" && lease->connected();

                const auto b = lease->perform_keep_alive(
                    "127.0.0.1", port, "GET", "/pool-b2",
                    std::span<const drogonx::http::HeaderView>{}, {},
                    std::chrono::milliseconds{3000});
                const auto *br = lease->response();
                const bool b_ok = b == drogonx::http::ClientStatus::complete &&
                    br != nullptr && br->response.status_code == 200 &&
                    br->response.body == "/pool-b2" && lease->connected();
                second_ok = a_ok && b_ok;
            });

        first_worker.join();
        second_worker.join();

        const bool returned = pool.available() == 2;
        auto reused = pool.acquire_for(std::chrono::milliseconds{100});
        bool third_ok = false;
        if (reused) {
            const auto status = reused->perform_keep_alive(
                "127.0.0.1", port, "GET", "/pool-reused",
                std::span<const drogonx::http::HeaderView>{}, {},
                std::chrono::milliseconds{3000});
            const auto *response = reused->response();
            third_ok = status == drogonx::http::ClientStatus::complete &&
                response != nullptr && response->response.status_code == 200 &&
                response->response.body == "/pool-reused" && reused->connected();
        }
        reuse_ok = returned && static_cast<bool>(reused) && third_ok;

        // Pool close disconnects idle clients immediately, but does not steal a
        // checked-out session. Returning that lease after close disconnects it.
        pool.close();
        auto rejected = pool.acquire_for(std::chrono::milliseconds{10});
        const bool held_session_survived_close = reused && reused->connected();
        reused.release();

        close_semantics_ok = !rejected && held_session_survived_close &&
                             pool.closed() && pool.available() == 0;
    }

    bool server_closed = false;
    for (std::size_t attempt = 0; attempt < 2000; ++attempt) {
        if (server.active_connections() == 0) {
            server_closed = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    server.request_stop();
    loop.join();
    const auto stats = server.stats();

    require(first_ok && second_ok,
            "HTTP client pool serves parallel leases with sequential Keep-Alive requests");
    require(capacity_ok,
            "HTTP client pool has fixed capacity and timed backpressure");
    require(reuse_ok,
            "HTTP client pool returns and reuses persistent client sessions");
    require(close_semantics_ok,
            "HTTP client pool closes idle and returned sessions without stealing active leases");
    require(server_closed && stats.accepted_connections == 2 &&
            stats.requests == 5 && stats.closed_connections == 2,
            "HTTP client pool serves five requests over two persistent TCP sessions");
}

void test_http_client_chunked_response()
{
    const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    require(listener >= 0, "chunked-response fixture opens listener socket");
    int reuse = 1;
    (void)::setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    sockaddr_in endpoint{};
    endpoint.sin_family = AF_INET;
    endpoint.sin_port = htons(0);
    require(::inet_pton(AF_INET, "127.0.0.1", &endpoint.sin_addr) == 1,
            "chunked-response fixture parses loopback address");
    require(::bind(listener, reinterpret_cast<const sockaddr *>(&endpoint),
                   sizeof(endpoint)) == 0,
            "chunked-response fixture binds listener");
    require(::listen(listener, 1) == 0,
            "chunked-response fixture starts listening");
    socklen_t endpoint_size = sizeof(endpoint);
    require(::getsockname(listener, reinterpret_cast<sockaddr *>(&endpoint),
                          &endpoint_size) == 0,
            "chunked-response fixture discovers ephemeral port");
    const auto port = ntohs(endpoint.sin_port);

    std::atomic<bool> fixture_failed{false};
    std::thread peer([&] {
        const int fd = ::accept(listener, nullptr, nullptr);
        if (fd < 0) {
            fixture_failed.store(true, std::memory_order_relaxed);
            ::close(listener);
            return;
        }

        std::array<char, 1024> request{};
        std::size_t request_size = 0;
        while (request_size < request.size()) {
            const auto received = ::recv(fd, request.data() + request_size,
                                         request.size() - request_size, 0);
            if (received <= 0) break;
            request_size += static_cast<std::size_t>(received);
            if (std::string_view{request.data(), request_size}.find("\r\n\r\n") !=
                std::string_view::npos)
                break;
        }

        constexpr std::string_view response =
            "HTTP/1.1 200 OK\r\n"
            "Transfer-Encoding: chunked\r\n"
            "Connection: close\r\n"
            "\r\n"
            "4\r\nWiki\r\n"
            "5\r\npedia\r\n"
            "0\r\nX-Trace: yes\r\n\r\n";
        std::size_t sent = 0;
        while (sent < response.size()) {
            const auto count = ::send(fd, response.data() + sent,
                                      response.size() - sent, MSG_NOSIGNAL);
            if (count <= 0) {
                fixture_failed.store(true, std::memory_order_relaxed);
                break;
            }
            sent += static_cast<std::size_t>(count);
        }
        ::close(fd);
        ::close(listener);
    });

    drogonx::http::Http1Client<8192, 8192, 16, 2048> client;
    const auto status = client.perform("127.0.0.1", port, "GET", "/chunked",
        std::span<const drogonx::http::HeaderView>{}, std::string_view{},
        std::chrono::milliseconds{3000});
    peer.join();

    require(!fixture_failed.load(std::memory_order_relaxed),
            "chunked-response fixture exchanges bytes successfully");
    require(status == drogonx::http::ClientStatus::complete,
            "HTTP client accepts and decodes chunked response");
    const auto *parsed = client.response();
    require(parsed != nullptr && parsed->response.status_code == 200 &&
            parsed->response.body == "Wikipedia",
            "HTTP client returns decoded chunked response body");
    require(parsed->response.header("transfer-encoding") == "chunked",
            "HTTP client retains transfer-encoding response metadata");
}



struct AsyncGateContext
{
    std::atomic<bool> release{false};
    std::atomic<unsigned> started{0};
};

bool gated_http_handler(
    void *context,
    const drogonx::http::RequestView<16, 2048, 6144> &request,
    std::span<char> output, std::size_t &response_size,
    bool keep_alive) noexcept
{
    auto &gate = *static_cast<AsyncGateContext *>(context);
    gate.started.fetch_add(1, std::memory_order_release);
    while (!gate.release.load(std::memory_order_acquire))
        std::this_thread::yield();

    drogonx::http::ResponseWriter writer{output};
    if (writer.write(200, "OK", {}, request.target, keep_alive) !=
        drogonx::http::WriteStatus::complete)
        return false;
    response_size = writer.size();
    return true;
}



void test_io_uring_socket_sqe_preparation()
{
    try {
        drogonx::net::IoUring ring{8};
        sockaddr_storage address{};
        socklen_t address_length = sizeof(address);
        std::array<char, 64> buffer{};

        const auto *accept = ring.prepare_accept(
            7, reinterpret_cast<sockaddr *>(&address), &address_length,
            SOCK_NONBLOCK | SOCK_CLOEXEC, 0xA1U);
        require(accept != nullptr && accept->opcode == IORING_OP_ACCEPT &&
                accept->fd == 7 && accept->user_data == 0xA1U,
                "io_uring prepares an accept operation");

        const auto *receive = ring.prepare_recv(
            8, buffer.data(), static_cast<unsigned>(buffer.size()),
            MSG_DONTWAIT, 0xA2U);
        require(receive != nullptr && receive->opcode == IORING_OP_RECV &&
                receive->fd == 8 && receive->len == buffer.size() &&
                receive->user_data == 0xA2U,
                "io_uring prepares a bounded receive operation");

        const auto *send = ring.prepare_send(
            9, buffer.data(), 12U, MSG_NOSIGNAL, 0xA3U);
        require(send != nullptr && send->opcode == IORING_OP_SEND &&
                send->fd == 9 && send->len == 12U &&
                send->user_data == 0xA3U,
                "io_uring prepares a bounded send operation");

        const auto *close = ring.prepare_close(10, 0xA4U);
        require(close != nullptr && close->opcode == IORING_OP_CLOSE &&
                close->fd == 10 && close->user_data == 0xA4U,
                "io_uring prepares a close operation");

        const auto *cancel = ring.prepare_cancel(0xA3U, 0xA5U);
        require(cancel != nullptr && cancel->opcode == IORING_OP_ASYNC_CANCEL &&
                cancel->addr == 0xA3U && cancel->user_data == 0xA5U,
                "io_uring prepares cancellation by user_data");
    } catch (const std::system_error &error) {
        const int code = error.code().value();
        if (code == EPERM || code == EACCES || code == ENOSYS || code == EINVAL) {
            std::cout << "SKIPPED: io_uring unavailable in this environment ("
                      << code << ").\n";
            return;
        }
        throw;
    }
}

void test_io_uring_nop()
{
    try {
        drogonx::net::IoUring ring{8};
        require(ring.submission_capacity() >= 8,
                "io_uring reports an available submission ring");
        auto *entry = ring.get_sqe();
        require(entry != nullptr, "io_uring provides an SQE");
        entry->opcode = IORING_OP_NOP;
        entry->user_data = 0xD06U;

        (void)ring.submit_and_wait(1);
        const auto *completion = ring.wait_cqe();
        require(completion != nullptr, "io_uring returns a completion event");
        require(completion->user_data == 0xD06U,
                "io_uring preserves user_data through NOP completion");
        require(completion->res == 0,
                "io_uring NOP completes successfully");
        ring.advance_cq();
    } catch (const std::system_error &error) {
        const int code = error.code().value();
        if (code == EPERM || code == EACCES || code == ENOSYS || code == EINVAL) {
            std::cout << "SKIPPED: io_uring unavailable in this environment ("
                      << code << ").\n";
            return;
        }
        throw;
    }
}

void test_http_server_async_overload()
{
    using Server = drogonx::http::Http1Server<8, 8192, 8192, 16, 2048, 2>;
    AsyncGateContext gate;
    Server server{&gated_http_handler, &gate};
    server.enable_async_workers(1);
    const std::uint16_t port = server.start(0, "127.0.0.1");
    std::thread loop([&server] { server.run(); });

    std::array<int, 4> clients{-1, -1, -1, -1};
    std::array<std::array<char, 1024>, 4> responses{};
    std::array<std::size_t, 4> response_sizes{};
    bool setup_ok = true;

    for (std::size_t i = 0; i < clients.size(); ++i) {
        clients[i] = ::socket(AF_INET, SOCK_STREAM, 0);
        if (clients[i] < 0) { setup_ok = false; break; }
        timeval timeout{3, 0};
        (void)::setsockopt(clients[i], SOL_SOCKET, SO_RCVTIMEO,
                           &timeout, sizeof(timeout));
        sockaddr_in endpoint{};
        endpoint.sin_family = AF_INET;
        endpoint.sin_port = htons(port);
        (void)::inet_pton(AF_INET, "127.0.0.1", &endpoint.sin_addr);
        if (::connect(clients[i], reinterpret_cast<const sockaddr *>(&endpoint),
                      sizeof(endpoint)) != 0) {
            setup_ok = false;
            break;
        }
    }

    constexpr std::array<std::string_view, 4> requests{{
        "GET /a HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
        "GET /b HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
        "GET /c HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
        "GET /d HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n"}};

    if (setup_ok) {
        const auto first = requests[0];
        setup_ok = ::send(clients[0], first.data(), first.size(), MSG_NOSIGNAL) ==
                   static_cast<ssize_t>(first.size());
    }

    const auto start_deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds{3};
    while (setup_ok && gate.started.load(std::memory_order_acquire) == 0 &&
           std::chrono::steady_clock::now() < start_deadline)
        std::this_thread::yield();
    if (gate.started.load(std::memory_order_acquire) == 0)
        setup_ok = false;

    if (setup_ok) {
        for (std::size_t i = 1; i < clients.size(); ++i) {
            const auto request = requests[i];
            const auto sent = ::send(clients[i], request.data(),
                                     request.size(), MSG_NOSIGNAL);
            if (sent != static_cast<ssize_t>(request.size())) {
                setup_ok = false;
                break;
            }
        }
    }

    bool saw_503 = false;
    if (setup_ok) {
        std::array<pollfd, 4> poll_descriptors{};
        for (std::size_t i = 0; i < clients.size(); ++i)
            poll_descriptors[i] = {clients[i], POLLIN, 0};

        const auto overload_deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds{3};
        while (!saw_503 && std::chrono::steady_clock::now() < overload_deadline) {
            const int ready = ::poll(poll_descriptors.data(),
                                     static_cast<nfds_t>(poll_descriptors.size()), 100);
            if (ready <= 0) continue;
            for (std::size_t i = 0; i < poll_descriptors.size(); ++i) {
                if ((poll_descriptors[i].revents & POLLIN) == 0 ||
                    response_sizes[i] == responses[i].size())
                    continue;
                const auto received = ::recv(
                    clients[i], responses[i].data() + response_sizes[i],
                    responses[i].size() - response_sizes[i], 0);
                if (received > 0) {
                    response_sizes[i] += static_cast<std::size_t>(received);
                    const std::string_view view{
                        responses[i].data(), response_sizes[i]};
                    if (view.find("HTTP/1.1 503 Service Unavailable") !=
                        std::string_view::npos)
                        saw_503 = true;
                }
            }
        }
    }

    gate.release.store(true, std::memory_order_release);

    for (std::size_t i = 0; i < clients.size(); ++i) {
        if (clients[i] < 0) continue;
        for (;;) {
            if (response_sizes[i] == responses[i].size()) break;
            const auto received = ::recv(
                clients[i], responses[i].data() + response_sizes[i],
                responses[i].size() - response_sizes[i], 0);
            if (received > 0) {
                response_sizes[i] += static_cast<std::size_t>(received);
                continue;
            }
            break;
        }
    }

    for (const int fd : clients)
        if (fd >= 0) ::close(fd);
    server.request_stop();
    loop.join();

    require(setup_ok, "async overload fixture connects and submits requests");
    require(saw_503, "full async worker queue returns HTTP 503");
    unsigned successes = 0;
    unsigned overloads = 0;
    unsigned retry_after_responses = 0;
    for (std::size_t i = 0; i < responses.size(); ++i) {
        const std::string_view view{responses[i].data(), response_sizes[i]};
        if (view.find("HTTP/1.1 200 OK") != std::string_view::npos)
            ++successes;
        if (view.find("HTTP/1.1 503 Service Unavailable") != std::string_view::npos)
            ++overloads;
        if (view.find("Retry-After: 1\r\n") != std::string_view::npos)
            ++retry_after_responses;
    }
    require(successes == 3 && overloads == 1,
            "async server bounds queued work and serves the accepted set");
    require(retry_after_responses == 1,
            "overload rejection carries Retry-After backoff signal");
    require(server.stats().overload_responses == 1,
            "overload rejection is counted in server stats");
}


#endif



void test_websocket_session_and_encoder()
{
    using namespace drogonx::ws;
    std::array<std::byte, 64> first_frame{};
    std::array<std::byte, 64> second_frame{};
    std::array<std::byte, 64> ping_frame{};
    constexpr std::array<std::byte, 4> key1{
        std::byte{0x11}, std::byte{0x22}, std::byte{0x33}, std::byte{0x44}};
    constexpr std::array<std::byte, 4> key2{
        std::byte{0x55}, std::byte{0x66}, std::byte{0x77}, std::byte{0x12}};
    constexpr std::array<std::byte, 4> key3{
        std::byte{0x21}, std::byte{0x31}, std::byte{0x41}, std::byte{0x51}};
    constexpr std::array<std::byte, 3> part1{
        std::byte{'h'}, std::byte{'e'}, std::byte{'l'}};
    constexpr std::array<std::byte, 2> part2{
        std::byte{'l'}, std::byte{'o'}};
    constexpr std::array<std::byte, 1> ping_payload{std::byte{'!'}};
    std::size_t first_size = 0;
    std::size_t second_size = 0;
    std::size_t ping_size = 0;
    require(encode_frame(1, false, part1, true, key1, first_frame, first_size) ==
                EncodeStatus::complete,
            "client encoder creates masked non-final text frame");
    require(encode_frame(9, true, ping_payload, true, key2, ping_frame, ping_size) ==
                EncodeStatus::complete,
            "client encoder creates masked ping frame");
    require(encode_frame(0, true, part2, true, key3, second_frame, second_size) ==
                EncodeStatus::complete,
            "client encoder creates masked final continuation frame");

    WebSocketSession<64, 256> session{true};
    require(session.feed(std::span<const std::byte>{first_frame.data(), first_size}),
            "websocket session accepts initial fragment");
    require(session.next().status == SessionStatus::need_more,
            "non-final fragment waits for continuation");

    require(session.feed(std::span<const std::byte>{ping_frame.data(), ping_size}),
            "websocket session accepts interleaved ping");
    const auto ping = session.next();
    require(ping.status == SessionStatus::ping && ping.payload.size() == 1 &&
            ping.payload[0] == std::byte{'!'},
            "websocket session unmasks and exposes interleaved ping");

    require(session.feed(std::span<const std::byte>{second_frame.data(), second_size}),
            "websocket session accepts continuation");
    const auto message = session.next();
    require(message.status == SessionStatus::message && message.opcode == 1,
            "websocket session emits completed text message");
    const std::string_view text{reinterpret_cast<const char *>(message.payload.data()),
                                message.payload.size()};
    require(text == "hello", "websocket fragments are reassembled in order");

    const std::array<std::byte, 2> invalid_utf8{
        std::byte{0xc0}, std::byte{0xaf}};
    std::array<std::byte, 32> bad_frame{};
    std::size_t bad_size = 0;
    require(encode_frame(1, true, invalid_utf8, true, key1,
                         bad_frame, bad_size) == EncodeStatus::complete,
            "encoder builds invalid text frame for negative validation");
    WebSocketSession<64, 128> invalid_session{true};
    require(invalid_session.feed(
                std::span<const std::byte>{bad_frame.data(), bad_size}),
            "invalid utf8 test frame accepted into input buffer");
    require(invalid_session.next().status == SessionStatus::protocol_error,
            "invalid UTF-8 text message is rejected");

    const std::array<std::byte, 2> reserved_close{
        std::byte{0x03}, std::byte{0xed}}; // 1005: reserved
    std::array<std::byte, 32> close_frame{};
    std::size_t close_size = 0;
    require(encode_frame(8, true, reserved_close, true, key2,
                         close_frame, close_size) == EncodeStatus::complete,
            "encoder builds close frame for status validation");
    WebSocketSession<64, 128> close_session{true};
    require(close_session.feed(
                std::span<const std::byte>{close_frame.data(), close_size}),
            "close frame accepted into bounded input");
    require(close_session.next().status == SessionStatus::protocol_error,
            "reserved WebSocket close code is rejected");

    std::array<std::byte, 1> too_small{};
    std::size_t not_written = 99;
    require(encode_frame(1, true, part1, false, {}, too_small, not_written) ==
                EncodeStatus::output_too_small && not_written == 0,
            "frame encoder reports insufficient destination capacity");

        const std::array<std::byte, 2> tls_reserved_close{
            std::byte{0x03}, std::byte{0xf7}}; // 1015: reserved
        std::array<std::byte, 32> tls_close_frame{};
        std::size_t tls_close_size = 0;
        require(encode_frame(8, true, tls_reserved_close, true, key2,
                             tls_close_frame, tls_close_size) == EncodeStatus::complete,
                "encoder creates TLS-reserved close frame for validation");
        WebSocketSession<64, 128> tls_close_session{true};
        require(tls_close_session.feed(
                    std::span<const std::byte>{tls_close_frame.data(), tls_close_size}),
                "TLS-reserved close frame is buffered");
        require(tls_close_session.next().status == SessionStatus::protocol_error,
                "TLS-reserved close code 1015 is rejected");
    
        std::array<std::byte, 130> large_payload{};
        large_payload.fill(std::byte{0x5a});
        std::array<std::byte, 160> extended_frame{};
        std::size_t extended_size = 0;
        require(encode_frame(2, true, large_payload, false, {}, extended_frame,
                             extended_size) == EncodeStatus::complete,
                "encoder emits 16-bit extended payload length");
        const auto extended = parse_frame(
            std::span<const std::byte>{extended_frame.data(), extended_size}, false, 256);
        require(extended.status == FrameStatus::complete &&
                extended.frame.payload_length == large_payload.size(),
                "parser reads canonical extended payload length");
}



void test_http_request_writer()
{
    std::array<char, 512> output{};
    drogonx::http::RequestWriter writer{std::span<char>{output}};
    const std::array<drogonx::http::HeaderView, 1> headers{{
        {"Content-Type", "application/json"}}};
    require(writer.write("POST", "/api/items", "example.test", headers,
                         "{\"x\":1}") ==
                drogonx::http::RequestWriteStatus::complete,
            "request writer creates valid HTTP/1.1 request");
    const std::string_view wire{writer.bytes().data(), writer.size()};
    require(wire.starts_with("POST /api/items HTTP/1.1\r\nHost: example.test\r\n"),
            "request writer emits request line and host");
    require(wire.find("Content-Length: 7\r\n") != std::string_view::npos,
            "request writer derives body length");
    require(wire.ends_with("{\"x\":1}"),
            "request writer appends body after header terminator");

    const std::array<drogonx::http::HeaderView, 1> forbidden{{
        {"Content-Length", "999"}}};
    require(writer.write("GET", "/", "example.test", forbidden, "") ==
                drogonx::http::RequestWriteStatus::unsupported_framing,
            "request writer blocks caller-controlled framing");

    require(writer.write("G ET", "/", "example.test", {}, "") ==
                drogonx::http::RequestWriteStatus::invalid_method,
            "request writer rejects invalid method tokens");
    require(writer.write("GET", "/a\r\nInjected: x", "example.test", {}, "") ==
                drogonx::http::RequestWriteStatus::invalid_target,
            "request writer rejects request-target injection");

    require(writer.write("GET", "/", "bad host", {}, "") ==
                drogonx::http::RequestWriteStatus::invalid_host,
            "request writer rejects whitespace in Host");

    const std::array<drogonx::http::HeaderView, 1> control_headers{{
        {"X-Test", std::string_view{"bad\x01value", 9}}}};
    require(writer.write("GET", "/", "example.test", control_headers, "") ==
                drogonx::http::RequestWriteStatus::invalid_header,
            "request writer rejects non-tab control bytes");


    std::array<char, 8> too_short{};
    drogonx::http::RequestWriter short_writer{std::span<char>{too_short}};
    require(short_writer.write("GET", "/", "x", {}, "") ==
                drogonx::http::RequestWriteStatus::output_too_small,
            "request writer reports bounded output exhaustion");
}

void test_http_response_parser()
{
    using drogonx::http::ResponseParseStatus;
    constexpr std::string_view wire =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/plain\r\n"
        "Content-Length: 5\r\n"
        "\r\n"
        "helloNEXT";
    const auto parsed = drogonx::http::parse_response(wire);
    require(parsed.status == ResponseParseStatus::complete,
            "valid Content-Length response parses");
    require(parsed.response.status_code == 200 &&
            parsed.response.reason == "OK",
            "response status code and reason are exposed");
    require(parsed.response.header("content-type") == "text/plain",
            "response header lookup is case-insensitive");
    require(parsed.response.body == "hello" &&
            parsed.response.consumed_bytes == wire.size() - 4,
            "response parser preserves pipelined bytes");

    const auto partial = drogonx::http::parse_response(
        "HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\nxy");
    require(partial.status == ResponseParseStatus::need_more,
            "partial response body asks for more bytes");
    const auto truncated = drogonx::http::parse_response(
        "HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\nxy", false, true);
    require(truncated.status == ResponseParseStatus::malformed,
            "EOF before Content-Length body completion is rejected");

    const auto head = drogonx::http::parse_response(
        "HTTP/1.1 200 OK\r\nContent-Length: 4096\r\n\r\n", true);
    require(head.status == ResponseParseStatus::complete &&
            head.response.body.empty(),
            "HEAD response has no body even with representation length");

    const auto not_modified = drogonx::http::parse_response(
        "HTTP/1.1 304 Not Modified\r\nContent-Length: 100\r\n\r\n");
    require(not_modified.status == ResponseParseStatus::complete &&
            not_modified.response.body.empty(),
            "304 response has no message body");

    const auto interim = drogonx::http::parse_response(
        "HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 204 No Content\r\n\r\n");
    require(interim.status == ResponseParseStatus::complete &&
            interim.response.status_code == 100 &&
            interim.response.consumed_bytes == 25,
            "informational response boundary is exposed for next parse");

    const auto close_delimited = drogonx::http::parse_response(
        "HTTP/1.0 200 OK\r\nConnection: close\r\n\r\nbody");
    require(close_delimited.status == ResponseParseStatus::need_more,
            "close-delimited response waits for EOF");
    const auto at_eof = drogonx::http::parse_response(
        "HTTP/1.0 200 OK\r\nConnection: close\r\n\r\nbody", false, true);
    require(at_eof.status == ResponseParseStatus::complete &&
            at_eof.response.body == "body",
            "close-delimited response completes at EOF");

    const auto transfer_encoding = drogonx::http::parse_response(
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n");
    require(transfer_encoding.status == ResponseParseStatus::chunked_body,
            "response parser exposes chunked framing for bounded decoding");

    const auto unsupported_transfer = drogonx::http::parse_response(
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip\r\n\r\n");
    require(unsupported_transfer.status ==
                ResponseParseStatus::unsupported_transfer_encoding,
            "response parser rejects unsupported transfer coding");

    const auto conflicting_response_framing = drogonx::http::parse_response(
        "HTTP/1.1 200 OK\r\nContent-Length: 4\r\n"
        "Transfer-Encoding: chunked\r\n\r\n");
    require(conflicting_response_framing.status == ResponseParseStatus::malformed,
            "response parser rejects conflicting Content-Length and Transfer-Encoding");

    const auto duplicate_length = drogonx::http::parse_response(
        "HTTP/1.1 200 OK\r\nContent-Length: 1\r\nContent-Length: 1\r\n\r\nx");
    require(duplicate_length.status == ResponseParseStatus::malformed,
            "duplicate response Content-Length is rejected");
}



void test_mpmc_queue_concurrent()
{
    constexpr std::size_t producer_count = 4;
    constexpr std::size_t consumer_count = 4;
    constexpr std::uint32_t items_per_producer = 20000;
    constexpr std::uint32_t total_items =
        static_cast<std::uint32_t>(producer_count) * items_per_producer;

    drogonx::runtime::BoundedMpmcQueue<std::uint32_t, 1024> queue;
    std::array<std::atomic<unsigned>, total_items> seen{};
    for (auto &entry : seen)
        entry.store(0, std::memory_order_relaxed);

    std::atomic<std::uint32_t> consumed{0};
    std::atomic<unsigned> producers_finished{0};
    std::atomic<bool> failed{false};

    std::array<std::thread, producer_count> producers;
    std::array<std::thread, consumer_count> consumers;

    for (std::size_t producer = 0; producer < producer_count; ++producer) {
        producers[producer] = std::thread([&, producer] {
            const auto first = static_cast<std::uint32_t>(producer) * items_per_producer;
            for (std::uint32_t i = 0; i < items_per_producer; ++i) {
                const std::uint32_t value = first + i;
                while (!queue.try_push(value)) {
                    if (failed.load(std::memory_order_relaxed))
                        break;
                    std::this_thread::yield();
                }
            }
            producers_finished.fetch_add(1, std::memory_order_release);
        });
    }

    for (std::size_t consumer = 0; consumer < consumer_count; ++consumer) {
        consumers[consumer] = std::thread([&] {
            for (;;) {
                std::uint32_t value = 0;
                if (queue.try_pop(value)) {
                    if (value >= total_items ||
                        seen[value].fetch_add(1, std::memory_order_relaxed) != 0) {
                        failed.store(true, std::memory_order_relaxed);
                    }
                    consumed.fetch_add(1, std::memory_order_release);
                    continue;
                }

                if (producers_finished.load(std::memory_order_acquire) ==
                        producer_count &&
                    consumed.load(std::memory_order_acquire) >= total_items)
                    return;
                std::this_thread::yield();
            }
        });
    }

    for (auto &producer : producers)
        producer.join();
    for (auto &consumer : consumers)
        consumer.join();

    require(!failed.load(std::memory_order_relaxed),
            "MPMC queue must not duplicate or corrupt values");
    require(consumed.load(std::memory_order_relaxed) == total_items,
            "MPMC queue transfers every value from all producers");
    for (const auto &entry : seen)
        require(entry.load(std::memory_order_relaxed) == 1,
                "MPMC queue transfers each item exactly once");
}




void test_mpmc_queue_full()
{
    drogonx::runtime::BoundedMpmcQueue<std::uint32_t, 2> queue;
    require(queue.try_push(11), "MPMC queue accepts its first slot");
    require(queue.try_push(22), "MPMC queue accepts its second slot");
    require(!queue.try_push(33), "MPMC queue applies fixed-capacity backpressure");
    std::uint32_t value = 0;
    require(queue.try_pop(value) && value == 11,
            "MPMC queue preserves FIFO order after full state");
    require(queue.try_push(33), "MPMC queue reuses a released slot");
    require(queue.try_pop(value) && value == 22,
            "MPMC queue returns the next reserved value");
    require(queue.try_pop(value) && value == 33,
            "MPMC queue returns the newly published value");
    require(!queue.try_pop(value), "MPMC queue reports empty after draining");
}


struct WorkerPoolGate
{
    std::atomic<bool> started{false};
    std::atomic<bool> release{false};
    std::atomic<std::uint64_t> completed{0};
};

void blocking_task(void *context) noexcept
{
    auto &gate = *static_cast<WorkerPoolGate *>(context);
    gate.started.store(true, std::memory_order_release);
    while (!gate.release.load(std::memory_order_acquire))
        std::this_thread::yield();
    gate.completed.fetch_add(1, std::memory_order_relaxed);
}

void gated_increment_task(void *context) noexcept
{
    static_cast<std::atomic<std::uint64_t> *>(context)->fetch_add(
        1, std::memory_order_relaxed);
}

void test_worker_pool_backpressure()
{
    WorkerPoolGate gate;
    std::atomic<std::uint64_t> queued_completed{0};
    drogonx::runtime::BoundedWorkerPool<2> pool{1};

    require(pool.submit({&blocking_task, &gate}),
            "worker pool accepts a task before saturation");
    while (!gate.started.load(std::memory_order_acquire))
        std::this_thread::yield();

    require(pool.submit({&gated_increment_task, &queued_completed}),
            "worker pool accepts first queued task");
    require(pool.submit({&gated_increment_task, &queued_completed}),
            "worker pool accepts second queued task");
    require(!pool.submit({&gated_increment_task, &queued_completed}),
            "worker pool rejects work when its bounded queue is full");

    gate.release.store(true, std::memory_order_release);
    pool.wait_idle();
    require(gate.completed.load(std::memory_order_relaxed) == 1 &&
            queued_completed.load(std::memory_order_relaxed) == 2,
            "worker pool drains in-flight and queued tasks");
    pool.stop();
}

void test_bounded_worker_pool()
{
    constexpr std::size_t producer_count = 4;
    constexpr std::uint64_t tasks_per_producer = 10000;
    constexpr std::uint64_t total_tasks =
        producer_count * tasks_per_producer;

    std::atomic<std::uint64_t> completed{0};
    drogonx::runtime::BoundedWorkerPool<256> pool{4};
    require(pool.worker_count() == 4,
            "worker pool creates the requested number of workers");

    std::array<std::thread, producer_count> producers;
    for (std::size_t producer = 0; producer < producer_count; ++producer) {
        producers[producer] = std::thread([&] {
            for (std::uint64_t i = 0; i < tasks_per_producer;) {
                if (pool.submit({&increment_task, &completed}))
                    ++i;
                else
                    std::this_thread::yield();
            }
        });
    }

    for (auto &producer : producers)
        producer.join();

    pool.wait_idle();
    require(pool.pending() == 0,
            "worker pool reports idle after all accepted tasks complete");
    require(completed.load(std::memory_order_relaxed) == total_tasks,
            "worker pool executes all tasks from concurrent producers");

    pool.stop();
    require(!pool.submit({&increment_task, &completed}),
            "stopped worker pool rejects additional tasks");
}



void test_simdjson_adapter()
{
#if defined(DROGONX_HAS_SIMDJSON)
    drogonx::json::DomParser parser;
    constexpr std::string_view input =
        R"({"service":"DrogonX","answer":42,"enabled":true})";
    auto parsed = parser.parse(input);
    simdjson::dom::element document;
    require(parsed.get(document) == simdjson::SUCCESS,
            "simdjson DOM adapter parses a JSON document");

    std::string_view service;
    std::uint64_t answer = 0;
    bool enabled = false;
    require(document["service"].get(service) == simdjson::SUCCESS,
            "simdjson reads a string field");
    require(document["answer"].get(answer) == simdjson::SUCCESS,
            "simdjson reads an integer field");
    require(document["enabled"].get(enabled) == simdjson::SUCCESS,
            "simdjson reads a boolean field");
    require(service == "DrogonX" && answer == 42 && enabled,
            "simdjson values match source JSON");

    auto reused = parser.parse(R"({"generation":2,"ok":true})");
    simdjson::dom::element reused_document;
    require(reused.get(reused_document) == simdjson::SUCCESS,
            "simdjson parser can be reused with its owned padded input");
    std::uint64_t generation = 0;
    bool reused_ok = false;
    require(reused_document["generation"].get(generation) == simdjson::SUCCESS &&
            reused_document["ok"].get(reused_ok) == simdjson::SUCCESS &&
            generation == 2 && reused_ok,
            "simdjson parser reuse reads the new document");

    auto malformed = parser.parse(R"({"broken":)");
    simdjson::dom::element invalid_document;
    require(malformed.get(invalid_document) != simdjson::SUCCESS,
            "simdjson adapter propagates malformed JSON errors");
#else
    require(!drogonx::json::simdjson_available,
            "JSON adapter reports when simdjson is not configured");
#endif
}



void test_sqlite_connection()
{
#if defined(DROGONX_HAS_SQLITE3)
    drogonx::db::SqliteConnection database{":memory:", SQLITE_OPEN_READWRITE |
        SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX, 1000};
    database.exec("CREATE TABLE items(id INTEGER PRIMARY KEY, name TEXT NOT NULL, "
                  "amount REAL NOT NULL, payload BLOB)");
    {
        auto insert = database.prepare(
            "INSERT INTO items(name, amount, payload) VALUES (?, ?, ?)");
        constexpr std::array<std::byte, 3> payload{
            std::byte{0x10}, std::byte{0x20}, std::byte{0x30}};
        insert.bind(1, "DrogonX");
        insert.bind(2, 19.75);
        insert.bind_blob(3, payload);
        require(insert.step() == drogonx::db::SqliteStep::done,
                "SQLite executes a prepared INSERT statement");
        require(database.last_insert_rowid() == 1,
                "SQLite exposes inserted row ID");
        require(database.changes() == 1,
                "SQLite reports modified row count");
    }

    {
        auto query = database.prepare(
            "SELECT name, amount, payload FROM items WHERE id = ?");
        query.bind(1, std::int64_t{1});
        require(query.step() == drogonx::db::SqliteStep::row,
                "SQLite prepared SELECT returns a row");
        require(query.column_text(0) == "DrogonX",
                "SQLite reads text columns");
        require(query.column_double(1) == 19.75,
                "SQLite reads floating-point columns");
        const auto blob = query.column_blob(2);
        require(blob.size() == 3 && blob[1] == std::byte{0x20},
                "SQLite reads bounded blob data");
        require(query.step() == drogonx::db::SqliteStep::done,
                "SQLite SELECT reaches end of result set");
    }

    database.begin();
    database.exec("UPDATE items SET amount = 99 WHERE id = 1");
    require(database.changes() == 1,
            "SQLite transaction update affects one row");
    database.rollback();

    auto verify = database.prepare("SELECT amount FROM items WHERE id = 1");
    require(verify.step() == drogonx::db::SqliteStep::row &&
            verify.column_double(0) == 19.75,
            "SQLite rollback restores the original value");

    auto null_and_empty = database.prepare("SELECT NULL, ''");
    require(null_and_empty.step() == drogonx::db::SqliteStep::row &&
            null_and_empty.column_is_null(0) &&
            null_and_empty.column_text(1).empty(),
            "SQLite distinguishes NULL and empty text");
#else
    require(true, "SQLite adapter remains optional when library is absent");
#endif
}



void test_postgres_connection()
{
#if defined(DROGONX_HAS_LIBPQ) && defined(__linux__)
    const char *dsn = std::getenv("DROGONX_TEST_POSTGRES_DSN");
    if (dsn == nullptr || *dsn == '\0') {
        std::cout << "SKIPPED: PostgreSQL DSN was not configured.\n";
        return;
    }

    drogonx::db::PostgresConnection database{dsn};
    require(database.healthy() && database.socket() >= 0,
            "PostgreSQL connection is established");

    const std::array<drogonx::db::PostgresParam, 2> values{{
        {"19", false}, {"23", false}}};
    auto sum = database.exec_params(
        "SELECT $1::INTEGER + $2::INTEGER AS total", values);
    require(sum.status() == PGRES_TUPLES_OK && sum.row_count() == 1 &&
            sum.value(0, 0) == "42",
            "PostgreSQL executes a parameterized synchronous query");

    (void)database.exec("CREATE TEMP TABLE drogonx_test_items(value INTEGER NOT NULL)");
    database.begin();
    const std::array<drogonx::db::PostgresParam, 1> insert_value{{{"7", false}}};
    (void)database.exec_params(
        "INSERT INTO drogonx_test_items(value) VALUES ($1::INTEGER)",
        insert_value);
    database.rollback();
    auto count = database.exec("SELECT COUNT(*)::TEXT FROM drogonx_test_items");
    require(count.value(0, 0) == "0",
            "PostgreSQL transaction rollback removes uncommitted rows");

    database.set_nonblocking(true);
    database.send_params_async(
        "SELECT $1::INTEGER * $2::INTEGER AS product", values);
    while (database.flush() == 1) {
        pollfd writable{database.socket(), POLLOUT, 0};
        const int ready = ::poll(&writable, 1, 3000);
        require(ready > 0 && (writable.revents & POLLOUT) != 0,
                "PostgreSQL async query flush becomes writable");
    }

    while (database.busy()) {
        pollfd readable{database.socket(), POLLIN, 0};
        const int ready = ::poll(&readable, 1, 3000);
        require(ready > 0 && (readable.revents & POLLIN) != 0,
                "PostgreSQL async query socket becomes readable");
        (void)database.consume_input();
    }

    auto async_result = database.next_result();
    require(async_result && async_result.status() == PGRES_TUPLES_OK &&
            async_result.row_count() == 1 && async_result.value(0, 0) == "437",
            "PostgreSQL asynchronous parameterized query returns its result");
    auto end = database.next_result();
    require(!end, "PostgreSQL async result stream is fully drained");
    database.set_nonblocking(false);
#else
    require(true, "PostgreSQL adapter remains optional when libpq is absent");
#endif
}



#if defined(DROGONX_HAS_OPENSSL) && defined(__linux__)
std::pair<std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>,
          std::unique_ptr<X509, decltype(&X509_free)>>
make_test_tls_identity()
{
    std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> key_context{
        EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr), &EVP_PKEY_CTX_free};
    require(key_context != nullptr, "TLS fixture creates RSA key context");
    require(EVP_PKEY_keygen_init(key_context.get()) > 0,
            "TLS fixture initializes RSA key generation");
    require(EVP_PKEY_CTX_set_rsa_keygen_bits(key_context.get(), 2048) > 0,
            "TLS fixture chooses 2048-bit RSA");
    EVP_PKEY *raw_key = nullptr;
    require(EVP_PKEY_keygen(key_context.get(), &raw_key) > 0,
            "TLS fixture generates private key");
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key{raw_key, &EVP_PKEY_free};

    std::unique_ptr<X509, decltype(&X509_free)> certificate{X509_new(), &X509_free};
    require(certificate != nullptr, "TLS fixture creates certificate");
    require(X509_set_version(certificate.get(), 2) == 1,
            "TLS fixture sets X.509 v3 version");
    require(ASN1_INTEGER_set(X509_get_serialNumber(certificate.get()), 1) == 1,
            "TLS fixture sets certificate serial");
    require(X509_gmtime_adj(X509_getm_notBefore(certificate.get()), 0) != nullptr &&
            X509_gmtime_adj(X509_getm_notAfter(certificate.get()), 3600) != nullptr,
            "TLS fixture sets certificate validity");
    require(X509_set_pubkey(certificate.get(), key.get()) == 1,
            "TLS fixture embeds public key");

    X509_NAME *subject = X509_get_subject_name(certificate.get());
    require(subject != nullptr &&
            X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_ASC,
                reinterpret_cast<const unsigned char *>("localhost"), -1, -1, 0) == 1,
            "TLS fixture sets localhost subject");
    require(X509_set_issuer_name(certificate.get(), subject) == 1,
            "TLS fixture sets self-signed issuer");
    X509_EXTENSION *san = X509V3_EXT_conf_nid(
        nullptr, nullptr, NID_subject_alt_name, "DNS:localhost,IP:127.0.0.1");
    require(san != nullptr && X509_add_ext(certificate.get(), san, -1) == 1,
            "TLS fixture adds localhost subject alternative name");
    X509_EXTENSION_free(san);
    require(X509_sign(certificate.get(), key.get(), EVP_sha256()) > 0,
            "TLS fixture signs certificate");

    return {std::move(key), std::move(certificate)};
}
#endif



#if defined(DROGONX_HAS_OPENSSL) && defined(__linux__)
bool websocket_fallback_http_handler(
    void *, const drogonx::http::RequestView<16, 2048, 6144> &,
    std::span<char> output, std::size_t &response_size,
    bool keep_alive) noexcept
{
    drogonx::http::ResponseWriter writer{output};
    if (writer.write(404, "Not Found", {}, "not found", keep_alive) !=
        drogonx::http::WriteStatus::complete)
        return false;
    response_size = writer.size();
    return true;
}

bool websocket_echo_handler(
    void *, std::uint8_t request_opcode,
    std::span<const std::byte> request_payload,
    std::span<std::byte> response_payload,
    std::size_t &response_size,
    std::uint8_t &response_opcode) noexcept
{
    if (request_payload.size() > response_payload.size())
        return false;
    if (!request_payload.empty())
        std::memcpy(response_payload.data(), request_payload.data(),
                    request_payload.size());
    response_size = request_payload.size();
    response_opcode = request_opcode;
    return true;
}
#endif

void test_websocket_graceful_shutdown_code()
{
#if defined(DROGONX_HAS_OPENSSL) && defined(__linux__)
    using Server = drogonx::http::Http1Server<8, 8192, 8192, 16, 2048, 16, 4096>;
    Server server{&websocket_fallback_http_handler};
    server.enable_websocket(&websocket_echo_handler);
    const auto port = server.start(0, "127.0.0.1");
    std::thread loop{[&server] { server.run(); }};

    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    require(fd >= 0, "graceful WebSocket client socket opens");
    timeval timeout{3, 0};
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

    sockaddr_in endpoint{};
    endpoint.sin_family = AF_INET;
    endpoint.sin_port = htons(port);
    endpoint.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    require(::connect(fd, reinterpret_cast<const sockaddr *>(&endpoint),
                      sizeof(endpoint)) == 0,
            "graceful WebSocket client connects");

    constexpr std::string_view upgrade =
        "GET /chat HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n";
    std::size_t sent = 0;
    while (sent < upgrade.size()) {
        const auto count = ::send(fd, upgrade.data() + sent,
                                  upgrade.size() - sent, MSG_NOSIGNAL);
        if (count > 0)
            sent += static_cast<std::size_t>(count);
        else if (count < 0 && errno == EINTR)
            continue;
        else
            break;
    }
    require(sent == upgrade.size(), "graceful WebSocket Upgrade request is sent");

    std::array<char, 512> handshake{};
    std::size_t handshake_size = 0;
    while (handshake_size < handshake.size()) {
        const auto count = ::recv(fd, handshake.data() + handshake_size,
                                  handshake.size() - handshake_size, 0);
        require(count > 0, "graceful WebSocket receives the 101 response");
        handshake_size += static_cast<std::size_t>(count);
        if (std::string_view{handshake.data(), handshake_size}.find(
                "\r\n\r\n") != std::string_view::npos)
            break;
    }
    const std::string_view handshake_wire{handshake.data(), handshake_size};
    require(handshake_wire.find("HTTP/1.1 101 Switching Protocols\r\n") == 0,
            "graceful WebSocket session completes its HTTP Upgrade");

    server.request_graceful_stop(std::chrono::milliseconds{1000});
    std::array<std::byte, 4> close_frame{};
    std::size_t close_received = 0;
    while (close_received < close_frame.size()) {
        const auto count = ::recv(fd,
            reinterpret_cast<char *>(close_frame.data() + close_received),
            close_frame.size() - close_received, 0);
        if (count > 0)
            close_received += static_cast<std::size_t>(count);
        else if (count < 0 && errno == EINTR)
            continue;
        else
            break;
    }
    ::close(fd);
    loop.join();

    const auto parsed = drogonx::ws::parse_frame(
        std::span<const std::byte>{close_frame.data(), close_received}, false, 4096);
    require(parsed.status == drogonx::ws::FrameStatus::complete &&
            parsed.frame.opcode == 8 && parsed.frame.payload.size() == 2 &&
            parsed.frame.payload[0] == std::byte{0x03} &&
            parsed.frame.payload[1] == std::byte{0xe9},
            "graceful WebSocket shutdown sends Close code 1001 Going Away");
    require(server.stats().active_connections == 0,
            "graceful WebSocket shutdown releases the connection slot");
#else
    require(true, "WebSocket graceful shutdown skipped without Linux and OpenSSL");
#endif
}

void test_websocket_server_end_to_end()
{
#if defined(DROGONX_HAS_OPENSSL) && defined(__linux__)
    using Server = drogonx::http::Http1Server<8, 8192, 8192, 16, 2048, 1024, 4096>;
    Server server{&websocket_fallback_http_handler};
    server.enable_websocket(&websocket_echo_handler);
    const std::uint16_t port = server.start(0, "127.0.0.1");
    std::thread loop([&server] { server.run(); });

    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    require(fd >= 0, "WebSocket test client socket opens");
    timeval timeout{5, 0};
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    (void)::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

    sockaddr_in endpoint{};
    endpoint.sin_family = AF_INET;
    endpoint.sin_port = htons(port);
    require(::inet_pton(AF_INET, "127.0.0.1", &endpoint.sin_addr) == 1,
            "WebSocket client loopback address parses");
    require(::connect(fd, reinterpret_cast<const sockaddr *>(&endpoint),
                      sizeof(endpoint)) == 0,
            "WebSocket client connects to server");

    auto send_all = [&](const char *data, std::size_t size) {
        std::size_t offset = 0;
        while (offset < size) {
            const auto sent = ::send(fd, data + offset, size - offset, MSG_NOSIGNAL);
            if (sent <= 0) return false;
            offset += static_cast<std::size_t>(sent);
        }
        return true;
    };
    auto receive_exact = [&](std::byte *data, std::size_t size) {
        std::size_t offset = 0;
        while (offset < size) {
            const auto received = ::recv(fd, data + offset, size - offset, 0);
            if (received <= 0) return false;
            offset += static_cast<std::size_t>(received);
        }
        return true;
    };

    constexpr std::string_view upgrade =
        "GET /chat HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Upgrade: websocket\r\n"
        "Connection: keep-alive, Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n";
    bool exchange_ok = send_all(upgrade.data(), upgrade.size());

    std::array<char, 512> handshake_response{};
    std::size_t handshake_size = 0;
    while (exchange_ok && handshake_size < handshake_response.size()) {
        const auto received = ::recv(fd, handshake_response.data() + handshake_size,
            handshake_response.size() - handshake_size, 0);
        if (received <= 0) { exchange_ok = false; break; }
        handshake_size += static_cast<std::size_t>(received);
        if (std::string_view{handshake_response.data(), handshake_size}.find(
                "\r\n\r\n") != std::string_view::npos)
            break;
    }
    const std::string_view handshake_wire{
        handshake_response.data(), handshake_size};
    exchange_ok = exchange_ok &&
        handshake_wire.find("HTTP/1.1 101 Switching Protocols\r\n") == 0 &&
        handshake_wire.find("Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") !=
            std::string_view::npos;

    constexpr std::array<std::byte, 4> mask_key{
        std::byte{0x12}, std::byte{0x34}, std::byte{0x56}, std::byte{0x78}};
    constexpr std::array<std::byte, 5> message{
        std::byte{'h'}, std::byte{'e'}, std::byte{'l'},
        std::byte{'l'}, std::byte{'o'}};
    std::array<std::byte, 128> frame{};
    std::size_t frame_size = 0;
    if (exchange_ok) {
        exchange_ok = drogonx::ws::encode_frame(
            1, true, message, true, mask_key, frame, frame_size) ==
                drogonx::ws::EncodeStatus::complete &&
            send_all(reinterpret_cast<const char *>(frame.data()), frame_size);
    }

    std::array<std::byte, 128> response_frame{};
    if (exchange_ok)
        exchange_ok = receive_exact(response_frame.data(), 7);
    auto parsed_message = drogonx::ws::parse_frame(
        std::span<const std::byte>{response_frame.data(), 7}, false, 4096);
    exchange_ok = exchange_ok &&
        parsed_message.status == drogonx::ws::FrameStatus::complete &&
        parsed_message.frame.opcode == 1 &&
        parsed_message.frame.payload.size() == message.size() &&
        std::equal(message.begin(), message.end(),
                   parsed_message.frame.payload.begin());

    constexpr std::array<std::byte, 1> ping_payload{std::byte{'!'}};
    constexpr std::array<std::byte, 3> second_message{
        std::byte{'b'}, std::byte{'y'}, std::byte{'e'}};
    std::array<std::byte, 256> coalesced_frames{};
    std::size_t coalesced_size = 0;
    std::size_t ping_size = 0;
    if (exchange_ok) {
        exchange_ok = drogonx::ws::encode_frame(
            9, true, ping_payload, true, mask_key, frame, ping_size) ==
                drogonx::ws::EncodeStatus::complete;
        if (exchange_ok) {
            std::memcpy(coalesced_frames.data(), frame.data(), ping_size);
            coalesced_size = ping_size;
            std::size_t second_size = 0;
            exchange_ok = drogonx::ws::encode_frame(
                1, true, second_message, true, mask_key, frame, second_size) ==
                    drogonx::ws::EncodeStatus::complete;
            if (exchange_ok) {
                std::memcpy(coalesced_frames.data() + coalesced_size,
                            frame.data(), second_size);
                coalesced_size += second_size;
                exchange_ok = send_all(
                    reinterpret_cast<const char *>(coalesced_frames.data()),
                    coalesced_size);
            }
        }
    }

    response_frame.fill(std::byte{0});
    if (exchange_ok)
        exchange_ok = receive_exact(response_frame.data(), 3);
    const auto parsed_pong = drogonx::ws::parse_frame(
        std::span<const std::byte>{response_frame.data(), 3}, false, 4096);
    exchange_ok = exchange_ok &&
        parsed_pong.status == drogonx::ws::FrameStatus::complete &&
        parsed_pong.frame.opcode == 10 &&
        parsed_pong.frame.payload.size() == 1 &&
        parsed_pong.frame.payload[0] == std::byte{'!'};

    response_frame.fill(std::byte{0});
    if (exchange_ok)
        exchange_ok = receive_exact(response_frame.data(), 5);
    const auto second_echo = drogonx::ws::parse_frame(
        std::span<const std::byte>{response_frame.data(), 5}, false, 4096);
    exchange_ok = exchange_ok &&
        second_echo.status == drogonx::ws::FrameStatus::complete &&
        second_echo.frame.opcode == 1 &&
        second_echo.frame.payload.size() == second_message.size() &&
        std::equal(second_message.begin(), second_message.end(),
                   second_echo.frame.payload.begin());

    constexpr std::array<std::byte, 2> close_payload{
        std::byte{0x03}, std::byte{0xe8}};
    frame_size = 0;
    if (exchange_ok) {
        exchange_ok = drogonx::ws::encode_frame(
            8, true, close_payload, true, mask_key, frame, frame_size) ==
                drogonx::ws::EncodeStatus::complete &&
            send_all(reinterpret_cast<const char *>(frame.data()), frame_size);
    }
    response_frame.fill(std::byte{0});
    if (exchange_ok)
        exchange_ok = receive_exact(response_frame.data(), 4);
    const auto parsed_close = drogonx::ws::parse_frame(
        std::span<const std::byte>{response_frame.data(), 4}, false, 4096);
    exchange_ok = exchange_ok &&
        parsed_close.status == drogonx::ws::FrameStatus::complete &&
        parsed_close.frame.opcode == 8 &&
        parsed_close.frame.payload.size() == 2 &&
        parsed_close.frame.payload[0] == close_payload[0] &&
        parsed_close.frame.payload[1] == close_payload[1];

    ::close(fd);
    server.request_stop();
    loop.join();
    const auto stats = server.stats();
    require(exchange_ok,
            "WebSocket server upgrades, echoes text, responds to ping and closes cleanly");
    require(stats.accepted_connections == 1 && stats.closed_connections == 1 &&
            stats.active_connections == 0 && stats.websocket_upgrades == 1,
            "WebSocket stats track accepted, upgraded and closed sessions");
    require(stats.websocket_messages == 2 && stats.websocket_pings == 1 &&
            stats.bytes_received > 0 && stats.bytes_sent > 0,
            "WebSocket stats track messages, Ping control frames and network bytes");
#else
    require(true, "WebSocket server integration skipped without Linux and OpenSSL");
#endif
}

void test_https_server_end_to_end()
{
#if defined(DROGONX_HAS_OPENSSL) && defined(__linux__)
    using Server = drogonx::http::Http1Server<8, 8192, 8192, 16, 2048>;
    auto [key, certificate] = make_test_tls_identity();

    drogonx::net::TlsContext server_context{drogonx::net::TlsRole::server, false};
    server_context.set_server_identity(certificate.get(), key.get());
    drogonx::net::TlsContext client_context{drogonx::net::TlsRole::client, true};
    client_context.add_trusted_certificate(certificate.get());

    Server server{&echo_http_handler};
    server.enable_tls(server_context);
    const std::uint16_t port = server.start(0, "127.0.0.1");
    std::thread loop([&server] { server.run(); });

    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    require(fd >= 0, "HTTPS client socket opens");
    timeval timeout{5, 0};
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    (void)::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

    sockaddr_in endpoint{};
    endpoint.sin_family = AF_INET;
    endpoint.sin_port = htons(port);
    require(::inet_pton(AF_INET, "127.0.0.1", &endpoint.sin_addr) == 1,
            "HTTPS client loopback address parses");
    require(::connect(fd, reinterpret_cast<const sockaddr *>(&endpoint),
                      sizeof(endpoint)) == 0,
            "HTTPS client connects to TLS-enabled server");

    bool exchange_ok = false;
    {
        drogonx::net::TlsSession session{client_context, fd, "localhost"};
        const auto handshake = session.handshake();
        if (handshake.status == drogonx::net::TlsStatus::complete &&
            session.handshake_complete()) {
            constexpr std::string_view request =
                "GET /secure HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
            const auto written = session.write(std::span<const std::byte>{
                reinterpret_cast<const std::byte *>(request.data()), request.size()});
            if (written.status == drogonx::net::TlsStatus::complete &&
                written.bytes == request.size()) {
                std::array<std::byte, 1024> response{};
                const auto read = session.read(response);
                if (read.status == drogonx::net::TlsStatus::complete) {
                    const std::string_view wire{
                        reinterpret_cast<const char *>(response.data()), read.bytes};
                    exchange_ok =
                        wire.find("HTTP/1.1 200 OK\r\n") == 0 &&
                        wire.find("Content-Length: 7\r\n") != std::string_view::npos &&
                        wire.ends_with("/secure");
                }
            }
        }
    }

    ::close(fd);

    drogonx::http::Http1Client<8192, 8192, 16, 2048> http_client;
    const auto client_status = http_client.perform_tls_keep_alive(
        client_context, "localhost", port, "GET", "/via-https",
        std::span<const drogonx::http::HeaderView>{}, std::string_view{},
        std::chrono::milliseconds{5000});
    const auto *client_response = http_client.response();
    const bool client_exchange_ok =
        client_status == drogonx::http::ClientStatus::complete &&
        client_response != nullptr &&
        client_response->response.status_code == 200 &&
        client_response->response.body == "/via-https" &&
        http_client.connected();

    const auto second_client_status = http_client.perform_tls_keep_alive(
        client_context, "localhost", port, "GET", "/via-https-two",
        std::span<const drogonx::http::HeaderView>{}, std::string_view{},
        std::chrono::milliseconds{5000});
    const auto *second_client_response = http_client.response();
    const bool second_client_exchange_ok =
        second_client_status == drogonx::http::ClientStatus::complete &&
        second_client_response != nullptr &&
        second_client_response->response.status_code == 200 &&
        second_client_response->response.body == "/via-https-two" &&
        http_client.connected();

    // Changing the peer identity must discard the old pooled TLS connection.
    const auto ip_client_status = http_client.perform_tls(
        client_context, "127.0.0.1", port, "GET", "/via-ip",
        std::span<const drogonx::http::HeaderView>{}, std::string_view{},
        std::chrono::milliseconds{5000});
    const auto *ip_client_response = http_client.response();
    const bool ip_client_exchange_ok =
        ip_client_status == drogonx::http::ClientStatus::complete &&
        ip_client_response != nullptr &&
        ip_client_response->response.status_code == 200 &&
        ip_client_response->response.body == "/via-ip" &&
        !http_client.connected();

    server.request_stop();
    loop.join();
    const auto stats = server.stats();
    require(exchange_ok,
            "HTTPS server verifies TLS handshake and serves encrypted HTTP/1 request");
    require(client_exchange_ok && second_client_exchange_ok,
            "HTTPS client reuses one verified TLS session for sequential HTTP requests");
    require(ip_client_exchange_ok,
            "HTTPS client verifies an IP SAN and drops the previous pooled host connection");
    require(stats.accepted_connections == 3 && stats.closed_connections == 3 &&
            stats.active_connections == 0 && stats.tls_handshakes_completed == 3 &&
            stats.tls_handshakes_failed == 0,
            "HTTPS stats show one handshake for two requests on the same TLS connection");
    require(stats.requests == 4 && stats.bytes_received > 0 &&
            stats.bytes_sent > 0,
            "HTTPS stats include encrypted HTTP request and response traffic");
#else
    require(true, "HTTPS server integration skipped without Linux and OpenSSL");
#endif
}

void test_tls_local_handshake()
{
#if defined(DROGONX_HAS_OPENSSL) && defined(__linux__)
    auto [key, certificate] = make_test_tls_identity();
    drogonx::net::TlsContext server_context{drogonx::net::TlsRole::server, false};
    server_context.set_server_identity(certificate.get(), key.get());
    drogonx::net::TlsContext client_context{drogonx::net::TlsRole::client, true};
    client_context.add_trusted_certificate(certificate.get());

    int sockets[2]{-1, -1};
    require(::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0,
            "TLS fixture creates connected socket pair");
    timeval tls_timeout{5, 0};
    for (const int fd : sockets) {
        (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tls_timeout, sizeof(tls_timeout));
        (void)::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tls_timeout, sizeof(tls_timeout));
    }

    std::atomic<bool> server_ok{false};
    std::thread server([&] {
        drogonx::net::TlsSession session{server_context, sockets[1]};
        const auto handshake = session.handshake();
        if (handshake.status != drogonx::net::TlsStatus::complete)
            return;
        std::array<std::byte, 4> request{};
        const auto read = session.read(request);
        if (read.status != drogonx::net::TlsStatus::complete ||
            read.bytes != request.size() ||
            request != std::array<std::byte, 4>{
                std::byte{'p'}, std::byte{'i'}, std::byte{'n'}, std::byte{'g'}})
            return;

        constexpr std::array<std::byte, 4> response{
            std::byte{'p'}, std::byte{'o'}, std::byte{'n'}, std::byte{'g'}};
        const auto written = session.write(response);
        if (written.status == drogonx::net::TlsStatus::complete &&
            written.bytes == response.size())
            server_ok.store(true, std::memory_order_release);
    });

    bool client_ok = false;
    {
        drogonx::net::TlsSession session{client_context, sockets[0], "localhost"};
        const auto handshake = session.handshake();
        if (handshake.status == drogonx::net::TlsStatus::complete &&
            session.handshake_complete()) {
            constexpr std::array<std::byte, 4> request{
                std::byte{'p'}, std::byte{'i'}, std::byte{'n'}, std::byte{'g'}};
            const auto written = session.write(request);
            if (written.status == drogonx::net::TlsStatus::complete &&
                written.bytes == request.size()) {
                std::array<std::byte, 4> response{};
                const auto read = session.read(response);
                client_ok = read.status == drogonx::net::TlsStatus::complete &&
                    read.bytes == response.size() &&
                    response == std::array<std::byte, 4>{
                        std::byte{'p'}, std::byte{'o'}, std::byte{'n'}, std::byte{'g'}};
            }
        }
    }

    server.join();
    ::close(sockets[0]);
    ::close(sockets[1]);
    require(server_ok.load(std::memory_order_acquire) && client_ok,
            "TLS validates the local certificate and hostname, then encrypts application data");
#else
    require(true, "TLS integration test skipped when OpenSSL or Linux is unavailable");
#endif
}



void test_websocket_handshake()
{
#if defined(DROGONX_HAS_OPENSSL)
    using namespace drogonx::ws;
    constexpr std::string_view request_wire =
        "GET /chat HTTP/1.1\r\n"
        "Host: server.example.com\r\n"
        "Upgrade: websocket\r\n"
        "Connection: keep-alive, Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "\r\n";
    const auto parsed = drogonx::http::parse_request<16, 2048, 1024>(
        request_wire);
    require(parsed.status == drogonx::http::ParseStatus::complete,
            "RFC 6455 sample upgrade request parses");

    std::array<char, 256> response{};
    const auto handshake = write_websocket_handshake(
        parsed.request, std::span<char>{response});
    require(handshake.status == HandshakeStatus::accepted,
            "RFC 6455 sample handshake is accepted");
    require(std::string_view{handshake.accept_value.data(), 28} ==
                "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=",
            "WebSocket handshake computes the RFC 6455 accept value");
    const std::string_view response_wire{
        response.data(), handshake.response_bytes};
    require(response_wire.find("HTTP/1.1 101 Switching Protocols\r\n") == 0 &&
            response_wire.find("Upgrade: websocket\r\n") != std::string_view::npos &&
            response_wire.find("Connection: Upgrade\r\n") != std::string_view::npos,
            "WebSocket handshake writes the required 101 headers");

    constexpr std::string_view missing_connection =
        "GET /chat HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n";
    const auto no_connection =
        drogonx::http::parse_request<16, 2048, 1024>(missing_connection);
    require(write_websocket_handshake(no_connection.request, response).status ==
                HandshakeStatus::invalid_connection,
            "WebSocket handshake requires Connection: Upgrade");

    constexpr std::string_view duplicate_key =
        "GET /chat HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n";
    const auto duplicate =
        drogonx::http::parse_request<16, 2048, 1024>(duplicate_key);
    require(write_websocket_handshake(duplicate.request, response).status ==
                HandshakeStatus::duplicate_required_header,
            "WebSocket handshake rejects duplicate key headers");

    constexpr std::string_view wrong_version =
        "GET /chat HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 12\r\n\r\n";
    const auto version =
        drogonx::http::parse_request<16, 2048, 1024>(wrong_version);
    require(write_websocket_handshake(version.request, response).status ==
                HandshakeStatus::invalid_websocket_version,
            "WebSocket handshake requires protocol version 13");

    std::array<char, 32> too_small{};
    require(write_websocket_handshake(parsed.request, too_small).status ==
                HandshakeStatus::output_too_small,
            "WebSocket handshake reports fixed output capacity exhaustion");
#else
    require(true, "WebSocket opening handshake skipped when OpenSSL is unavailable");
#endif
}


} // namespace

int main()
{
    test_queue_empty_full_and_order();
    test_queue_wraparound();
    test_queue_two_threads();
    test_mpmc_queue_concurrent();
    test_mpmc_queue_full();
    test_bounded_worker_pool();
    test_worker_pool_backpressure();
    test_fixed_buffer_resource();
    test_cpu_discovery();
    test_pinned_worker();
    test_pinned_scheduler();
    test_http_request_parser();
    test_http_request_writer();
    test_http_response_parser();
    test_response_writer();
    test_chunked_decoder();
    test_radix_router();
    test_websocket_frame_parser();
    test_websocket_session_and_encoder();
    test_websocket_handshake();
    test_connection_pool();
    test_sqlite_connection();
    test_postgres_connection();
    test_tls_local_handshake();
    test_https_server_end_to_end();
    test_websocket_server_end_to_end();
    test_websocket_graceful_shutdown_code();
    test_simdjson_adapter();
#if defined(__linux__)
    test_epoll_reactor();
    test_http_router_server_end_to_end();
    test_http_server_graceful_stop_drains_async_response();
    test_http_server_idle_timeout();
    test_http_server_connection_slot_reuse();
    test_http_server_group_end_to_end();
    test_http_server_end_to_end();
    test_http_client_keep_alive_reuses_connection();
    test_http_client_pool_parallel_keep_alive();
    test_http_client_chunked_response();
    test_http_server_async_overload();
    test_io_uring_socket_sqe_preparation();
    test_io_uring_nop();
#endif
    test_http_connection_state();
    test_timer_queue();
    test_numa_topology_and_arena();
    std::cout << "All DrogonX component tests passed.\n";


}
