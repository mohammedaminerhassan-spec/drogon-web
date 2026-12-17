// Phase UB-14 (Kafka) tests: flushAsync runs on the producer's DEDICATED
// flush worker, not the shared NoSQL executor (finding 1), and the worker
// shuts down cleanly (destructor never hangs, every flushAsync caller gets
// exactly one callback).
//
// No live broker: the closed loopback port means the outq is empty, so
// rd_kafka_flush(0) reports 0 immediately (phase_b42_m8 pattern).

#include "../nosql_lib/BoundedExecutor.h"

#include <drogon/nosql/KafkaProducer.h>

#include <atomic>
#include <chrono>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond)                                                     \
    do                                                                  \
    {                                                                   \
        ++g_checks;                                                     \
        if (!(cond))                                                    \
        {                                                               \
            ++g_failures;                                               \
            std::cerr << "FAIL " << __FILE__ << ":" << __LINE__         \
                      << "  " << #cond << "\n";                         \
        }                                                               \
    } while (0)

template <typename Pred>
static bool waitFor(Pred &&pred, int timeoutMs)
{
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline)
    {
        if (pred())
        {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return pred();
}

#if defined(USE_KAFKA)
static drogon::nosql::KafkaProducerConfig closedBrokerConfig()
{
    drogon::nosql::KafkaProducerConfig config;
    config.brokers = "127.0.0.1:19092"; // closed port
    config.flushTimeoutMs = 2000;
    return config;
}

static void kafkaFlushWorkerTests()
{
    // 1. Multiple concurrent flushAsync callbacks all fire (one worker
    //    services them in arrival order).
    {
        auto producer = drogon::nosql::KafkaProducer::newKafkaProducer(
            closedBrokerConfig());
        std::atomic<int> fired{0};
        std::atomic<int> lastRemaining{-99};
        for (int i = 0; i < 5; ++i)
        {
            producer->flushAsync([&fired, &lastRemaining](int remaining) {
                lastRemaining.store(remaining);
                fired.fetch_add(1);
            });
        }
        CHECK(waitFor([&]() { return fired.load() == 5; }, 10000));
        // Empty outq against a closed broker: fully flushed.
        CHECK(lastRemaining.load() == 0);
    }

    // 2. flushAsync does NOT occupy the shared bounded executor: saturate
    //    every shared worker + the whole queue, then a flush must still
    //    complete (the dedicated worker is unaffected).
    {
        auto &executor = drogon::nosql::sharedBoundedExecutor();
        std::atomic<bool> release{false};
        std::atomic<int> started{0};
        std::atomic<int> finished{0};
        const size_t workers = executor.workerCount();
        for (size_t i = 0; i < workers; ++i)
        {
            CHECK(executor.trySubmit([&]() {
                started.fetch_add(1);
                waitFor([&]() { return release.load(); }, 30000);
                finished.fetch_add(1);
            }));
        }
        CHECK(waitFor([&]() { return started.load() ==
                                      static_cast<int>(workers); },
                      5000));
        // Fill the queued-task bound as well.
        while (executor.trySubmit([]() {}))
        {
        }
        auto producer = drogon::nosql::KafkaProducer::newKafkaProducer(
            closedBrokerConfig());
        std::atomic<int> flushed{0};
        producer->flushAsync([&flushed](int) { flushed.fetch_add(1); });
        CHECK(waitFor([&]() { return flushed.load() == 1; }, 10000));
        release.store(true);
        // queuedCount()==0 alone is NOT enough: it only proves the
        // tasks were dequeued, not that they finished. The saturation
        // lambdas capture started/release/finished by reference, so
        // the scope must not exit until every one of them RETURNED
        // (ASan stack-use-after-scope caught exactly this race).
        CHECK(waitFor(
            [&]() {
                return finished.load() == static_cast<int>(workers) &&
                       executor.queuedCount() == 0;
            },
            10000));
    }

    // 3. Destructor while flushes are pending: no hang, and every caller
    //    still gets exactly one callback (queued ones report -1, the
    //    in-flight one reports its current remaining count).
    {
        auto producer = drogon::nosql::KafkaProducer::newKafkaProducer(
            closedBrokerConfig());
        std::atomic<int> fired{0};
        for (int i = 0; i < 8; ++i)
        {
            producer->flushAsync([&fired](int) { fired.fetch_add(1); });
        }
        producer.reset(); // joins the flush worker; drains queued requests
        // The destructor may be deferred to the poll thread (its
        // in-flight pollOnce() holds a shared_ptr copy), so the drain
        // callbacks can land just after reset() returns: wait for them
        // instead of asserting synchronously.
        CHECK(waitFor([&]() { return fired.load() == 8; }, 10000));
    }

    // 4. Repeated create/destroy cycles leak no stuck worker: the process
    //    stays responsive and each producer's flush still completes.
    {
        for (int cycle = 0; cycle < 3; ++cycle)
        {
            auto producer = drogon::nosql::KafkaProducer::newKafkaProducer(
                closedBrokerConfig());
            std::atomic<int> fired{0};
            producer->flushAsync([&fired](int) { fired.fetch_add(1); });
            CHECK(waitFor([&]() { return fired.load() == 1; }, 10000));
        }
    }
}
#endif // USE_KAFKA

int main()
{
    try
    {
#if defined(USE_KAFKA)
        kafkaFlushWorkerTests();
#else
        std::cout << "USE_KAFKA not defined: no Kafka tests to run\n";
#endif
    }
    catch (const std::exception &err)
    {
        std::cerr << "UNCAUGHT exception: " << err.what() << "\n";
        ++g_failures;
    }
    catch (...)
    {
        std::cerr << "UNCAUGHT unknown exception\n";
        ++g_failures;
    }
    std::cout << "phase_ub14_kafka_tests: " << (g_checks - g_failures) << "/"
              << g_checks << " checks passed";
    if (g_failures > 0)
    {
        std::cout << " (" << g_failures << " FAILED)";
    }
    std::cout << "\n";
    return g_failures == 0 ? 0 : 1;
}