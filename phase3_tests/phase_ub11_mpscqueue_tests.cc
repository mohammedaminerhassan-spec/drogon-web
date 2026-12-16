// phase_ub11_mpscqueue_tests.cc — standalone suite for the MpscQueue
// node-storage rework (phase UB-11, audit finding 10).
//
// MpscQueue nodes now come from SlabAllocator size-class free lists
// instead of the global heap. Nodes are allocated by producers and
// reclaimed by the single consumer, so blocks migrate across threads'
// free lists (harmless by SlabAllocator's design). The memory orders
// in the queue are unchanged; this suite verifies the functional
// contract under multi-producer/single-consumer stress: every item is
// delivered exactly once (unique value encoding + per-slot occurrence
// counting on the consumer side), and move-only payloads work through
// the placement-new/destroy node path. Runs under ASan in CI.

#include <ultrantor/utils/LockFreeQueue.h>

#include <atomic>
#include <cstdint>
#include <iostream>
#include <memory>
#include <thread>
#include <vector>

namespace
{

int g_failures = 0;

#define CHECK(cond)                                                            \
    do                                                                         \
    {                                                                          \
        if (!(cond))                                                           \
        {                                                                      \
            std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": "        \
                      << #cond << std::endl;                                   \
            ++g_failures;                                                      \
        }                                                                      \
    } while (false)

void testBasicRoundTrip()
{
    ultrantor::MpscQueue<int> q;
    CHECK(q.empty());
    q.enqueue(1);
    q.enqueue(2);
    q.enqueue(3);
    CHECK(!q.empty());
    int a = 0;
    int b = 0;
    int c = 0;
    CHECK(q.dequeue(a));
    CHECK(q.dequeue(b));
    CHECK(q.dequeue(c));
    CHECK(q.empty());
    // Set membership (MPSC ordering is not guaranteed in general, but
    // with a single producer and no consumer contention the order is
    // FIFO in practice; still, check as a set to stay contract-true).
    const bool allThree =
        ((a == 1 || a == 2 || a == 3) && (b == 1 || b == 2 || b == 3) &&
         (c == 1 || c == 2 || c == 3)) &&
        (a != b) && (a != c) && (b != c);
    CHECK(allThree);
    int extra = 0;
    CHECK(!q.dequeue(extra));
    std::cout << "[ub11] MpscQueue basic round trip: done" << std::endl;
}

void testMoveOnlyPayloads()
{
    // Non-copyable payload exercises the move-construction node path
    // (placement new with T&&, destroy + slab reclaim on dequeue).
    ultrantor::MpscQueue<std::unique_ptr<int>> q;
    q.enqueue(std::make_unique<int>(42));
    std::unique_ptr<int> out;
    CHECK(q.dequeue(out));
    CHECK(out != nullptr);
    if (out)
    {
        CHECK(*out == 42);
    }
    CHECK(!q.dequeue(out));
    std::cout << "[ub11] MpscQueue move-only payloads: done" << std::endl;
}

void testMpscStress()
{
    // Multi-producer / single-consumer: 4 producers x 20000 uniquely
    // encoded items. The consumer verifies every value exactly once
    // (loss or duplication fails the occurrence count).
    ultrantor::MpscQueue<int> q;
    constexpr int kProducers = 4;
    constexpr int kItemsPerProducer = 20000;
    constexpr int kTotal = kProducers * kItemsPerProducer;

    std::atomic<int> producersFinished{0};
    std::vector<std::thread> producers;
    for (int p = 0; p < kProducers; ++p)
    {
        producers.emplace_back([&q, p, &producersFinished]() {
            for (int i = 0; i < kItemsPerProducer; ++i)
            {
                // Unique encoding: producer p owns [p*kItems, ...).
                q.enqueue(p * kItemsPerProducer + i);
            }
            producersFinished.fetch_add(1, std::memory_order_release);
        });
    }

    std::vector<int> occurrences(kTotal, 0);
    int item = 0;
    int64_t received = 0;
    // Single consumer (this thread): exit only when every producer is
    // done AND the queue is fully drained.
    for (;;)
    {
        if (q.dequeue(item))
        {
            if (item >= 0 && item < kTotal)
            {
                ++occurrences[item];
            }
            else
            {
                ++g_failures;  // out-of-range value: corruption
                std::cerr << "FAIL " << __FILE__ << ": out-of-range item "
                          << item << std::endl;
                break;
            }
            ++received;
        }
        else if (producersFinished.load(std::memory_order_acquire) ==
                 kProducers)
        {
            break;
        }
        else
        {
            std::this_thread::yield();
        }
    }
    for (auto &th : producers)
    {
        th.join();
    }

    CHECK(received == kTotal);
    int64_t wrongCount = 0;
    for (int i = 0; i < kTotal; ++i)
    {
        if (occurrences[i] != 1)
        {
            ++wrongCount;
        }
    }
    CHECK(wrongCount == 0);
    std::cout << "[ub11] MpscQueue MPSC stress (" << kProducers << "x"
              << kItemsPerProducer << " = " << kTotal
              << " items, each delivered exactly once): done" << std::endl;
}

}  // namespace

int main()
{
    testBasicRoundTrip();
    testMoveOnlyPayloads();
    testMpscStress();
    if (g_failures != 0)
    {
        std::cerr << "phase_ub11_mpscqueue_tests: " << g_failures
                  << " FAILURE(s)" << std::endl;
        return 1;
    }
    std::cout << "phase_ub11_mpscqueue_tests: ALL PASS" << std::endl;
    return 0;
}