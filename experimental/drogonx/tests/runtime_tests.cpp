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

} // namespace

int main()
{
    test_queue_empty_full_and_order();
    test_queue_wraparound();
    test_queue_two_threads();
    test_fixed_buffer_resource();
    test_cpu_discovery();
    test_pinned_worker();
    std::cout << "All DrogonX runtime foundation tests passed.\n";
}
