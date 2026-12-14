#include <drogonx/runtime/bounded_spsc_queue.hpp>
#include <drogonx/runtime/cpu_topology.hpp>
#include <drogonx/runtime/fixed_buffer_resource.hpp>
#include <drogonx/runtime/pinned_worker.hpp>
#include <drogonx/runtime/pinned_scheduler.hpp>
#include <drogonx/http/request_parser.hpp>

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <initializer_list>
#include <iostream>
#include <memory_resource>
#include <new>
#include <span>
#include <string_view>
#include <stdexcept>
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
    require(chunked.status == ParseStatus::unsupported_transfer_encoding,
            "chunked transfer coding is explicitly rejected");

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

    const auto too_large_header = drogonx::http::parse_request<64, 16>(
        "GET / HTTP/1.1\r\nHost: example.test\r\n\r\n");
    require(too_large_header.status == ParseStatus::header_too_large,
            "header byte limit is enforced");
}

} // namespace

int main()
{
    test_queue_empty_full_and_order();
    test_queue_wraparound();
    test_queue_two_threads();
    test_fixed_buffer_resource();
    test_cpu_discovery();
    test_pinned_worker();
    test_pinned_scheduler();
    test_http_request_parser();
    std::cout << "All DrogonX runtime foundation tests passed.\n";
}
