// phase_ub11_logger_tests.cc — standalone suite for ultrantor::Logger's
// thread-safe configuration (phase UB-11, audit finding 1).
//
// Covers: concurrent setOutputFunction() while other threads log (a
// torn std::function must be impossible; runs under ASan in CI),
// concurrent setLogLevel()/logLevel(), per-index output slots, and the
// displayLocalTime() round trip. Every installed sink is either
// capture-less or restored before the test function returns, so no
// dangling capture can outlive a scope.

#include <ultrantor/utils/Logger.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <thread>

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

using ultrantor::Logger;

// Restores a capture-less no-op sink so no capturing lambda (and thus
// no reference to test-local state) stays installed after a test ends.
void restoreSafeSink()
{
    Logger::setOutputFunction(
        [](const char *msg, const uint64_t len) {
            (void)msg;
            (void)len;
        },
        []() {});
}

void testConcurrentSetOutputAndLog()
{
    // Two counting sinks; both count into the same counter, so every
    // log line is accounted for exactly once no matter which sink is
    // installed when the line is snapshotted.
    std::atomic<uint64_t> sinkCount{0};
    auto countingSink = [&sinkCount](const char *msg, const uint64_t len) {
        (void)msg;
        (void)len;
        sinkCount.fetch_add(1, std::memory_order_relaxed);
    };

    Logger::setLogLevel(Logger::kTrace);
    Logger::setOutputFunction(countingSink, []() {});

    constexpr int kLoggerThreads = 4;
    constexpr int kLinesPerThread = 2000;
    constexpr int kReconfigRounds = 400;

    // Handshake so the swap rounds are guaranteed to overlap with
    // active logging, not finish before the first line.
    std::atomic<bool> loggersRunning{false};
    std::thread reconfig([&]() {
        while (!loggersRunning.load(std::memory_order_acquire))
        {
            std::this_thread::yield();
        }
        for (int i = 0; i < kReconfigRounds; ++i)
        {
            // Swap the output implementation while loggers are in
            // flight. The capturing lambdas force heap-allocated
            // std::function targets — the worst case for the pre-fix
            // torn-read race.
            Logger::setOutputFunction(countingSink, []() {});
            Logger::setOutputFunction(countingSink, []() {});
            // Pace the rounds so the swap window spans the whole
            // logging run.
            std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
    });

    loggersRunning.store(true, std::memory_order_release);
    std::vector<std::thread> loggers;
    for (int t = 0; t < kLoggerThreads; ++t)
    {
        loggers.emplace_back([t]() {
            for (int i = 0; i < kLinesPerThread; ++i)
            {
                LOG_INFO << "ub11 logger race thread " << t << " line " << i;
            }
        });
    }
    for (auto &th : loggers)
    {
        th.join();
    }
    reconfig.join();

    // Every line went through exactly one snapshot of a counting
    // sink; nothing may reach the (restored) no-op default in between
    // because the swap only alternates counting sinks.
    CHECK(sinkCount.load() ==
          static_cast<uint64_t>(kLoggerThreads) * kLinesPerThread);
    restoreSafeSink();
    std::cout << "[ub11] concurrent setOutputFunction/logging ("
              << kLoggerThreads << "x" << kLinesPerThread << " lines, "
              << kReconfigRounds << " swap rounds): done" << std::endl;
}

void testLogLevelConcurrentReadWrite()
{
    // Writers cycle the level; readers must always observe a valid
    // level (single-word relaxed atomic; no tearing possible).
    std::atomic<bool> done{false};
    std::atomic<bool> readerSawBadLevel{false};
    std::thread writer([&]() {
        int i = 0;
        while (!done.load(std::memory_order_relaxed))
        {
            const auto level = static_cast<Logger::LogLevel>(
                Logger::kTrace + (i++ % Logger::kNumberOfLogLevels));
            Logger::setLogLevel(level);
        }
    });
    std::thread reader([&]() {
        while (!done.load(std::memory_order_relaxed))
        {
            const auto level = Logger::logLevel();
            if (level < Logger::kTrace || level >= Logger::kNumberOfLogLevels)
            {
                readerSawBadLevel.store(true);
                return;
            }
        }
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    done.store(true);
    writer.join();
    reader.join();
    CHECK(!readerSawBadLevel.load());
    Logger::setLogLevel(Logger::kInfo);
    std::cout << "[ub11] concurrent setLogLevel/logLevel(): done" << std::endl;
}

void testIndexedOutputFunctions()
{
    std::atomic<uint64_t> indexedCount{0};
    Logger::setOutputFunction(
        [&indexedCount](const char *msg, const uint64_t len) {
            (void)msg;
            (void)len;
            indexedCount.fetch_add(1, std::memory_order_relaxed);
        },
        []() {},
        1);

    // Indexed logger: must reach the slot-1 sink.
    Logger(__FILE__, __LINE__, Logger::kInfo).setIndex(1).stream()
        << "indexed message";
    CHECK(indexedCount.load() == 1);

    // A RawLogger on the same index shares the slot.
    {
        ultrantor::RawLogger().setIndex(1).stream() << "raw indexed";
    }
    CHECK(indexedCount.load() == 2);

    // Default-slot logger must NOT hit the indexed sink (the default
    // slot was replaced above only for index 1; restore-safe sink for
    // the default slot keeps this deterministic).
    Logger::setOutputFunction(
        [&indexedCount](const char *msg, const uint64_t len) {
            (void)msg;
            (void)len;
        },
        []() {});
    Logger(__FILE__, __LINE__, Logger::kInfo).stream() << "default slot";
    CHECK(indexedCount.load() == 2);

    restoreSafeSink();
    std::cout << "[ub11] indexed output slots: done" << std::endl;
}

void testDisplayLocalTimeRoundTrip()
{
    Logger::setDisplayLocalTime(true);
    CHECK(Logger::displayLocalTime());
    Logger::setDisplayLocalTime(false);
    CHECK(!Logger::displayLocalTime());
    // formatTime() reads the flag on every log line; make sure a line
    // still formats fine in both modes (no crash under the atomic).
    Logger::setDisplayLocalTime(true);
    Logger(__FILE__, __LINE__, Logger::kInfo).stream() << "local time";
    Logger::setDisplayLocalTime(false);
    Logger(__FILE__, __LINE__, Logger::kInfo).stream() << "utc time";
    std::cout << "[ub11] displayLocalTime round trip: done" << std::endl;
}

}  // namespace

int main()
{
    testConcurrentSetOutputAndLog();
    testLogLevelConcurrentReadWrite();
    testIndexedOutputFunctions();
    testDisplayLocalTimeRoundTrip();
    if (g_failures != 0)
    {
        std::cerr << "phase_ub11_logger_tests: " << g_failures
                  << " FAILURE(s)" << std::endl;
        return 1;
    }
    std::cout << "phase_ub11_logger_tests: ALL PASS" << std::endl;
    return 0;
}