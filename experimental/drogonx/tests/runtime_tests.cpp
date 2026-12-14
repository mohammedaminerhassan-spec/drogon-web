#include <drogonx/runtime/bounded_spsc_queue.hpp>
#include <drogonx/runtime/cpu_topology.hpp>

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <iostream>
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
        for (std::uint64_t i = 0; i < count;)
            if (queue.try_push(i))
                ++i;
    });
    std::thread consumer([&] {
        for (std::uint64_t expected = 0; expected < count;)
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
    require(!failed.load(std::memory_order_relaxed), "concurrent SPSC transfer preserves values");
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
} // namespace

int main()
{
    test_queue_empty_full_and_order();
    test_queue_wraparound();
    test_queue_two_threads();
    test_cpu_discovery();
    std::cout << "All DrogonX runtime foundation tests passed.\n";
}
