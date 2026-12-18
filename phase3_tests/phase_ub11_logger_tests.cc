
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

    std::atomic<bool> loggersRunning{false};
    std::thread reconfig([&]() {
        while (!loggersRunning.load(std::memory_order_acquire))
        {
            std::this_thread::yield();
        }
        for (int i = 0; i < kReconfigRounds; ++i)
        {
            Logger::setOutputFunction(countingSink, []() {});
            Logger::setOutputFunction(countingSink, []() {});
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

    CHECK(sinkCount.load() ==
          static_cast<uint64_t>(kLoggerThreads) * kLinesPerThread);
    restoreSafeSink();
    std::cout << "[ub11] concurrent setOutputFunction/logging ("
              << kLoggerThreads << "x" << kLinesPerThread << " lines, "
              << kReconfigRounds << " swap rounds): done" << std::endl;
}

void testLogLevelConcurrentReadWrite()
{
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

    Logger(__FILE__, __LINE__, Logger::kInfo).setIndex(1).stream()
        << "indexed message";
    CHECK(indexedCount.load() == 1);

    {
        ultrantor::RawLogger().setIndex(1).stream() << "raw indexed";
    }
    CHECK(indexedCount.load() == 2);

    Logger::setOutputFunction(
        [](const char *msg, const uint64_t len) {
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
    Logger::setDisplayLocalTime(true);
    Logger(__FILE__, __LINE__, Logger::kInfo).stream() << "local time";
    Logger::setDisplayLocalTime(false);
    Logger(__FILE__, __LINE__, Logger::kInfo).stream() << "utc time";
    std::cout << "[ub11] displayLocalTime round trip: done" << std::endl;
}

}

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