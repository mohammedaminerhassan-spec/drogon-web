
#include <ultrantor/utils/ConcurrentTaskQueue.h>
#include <ultrantor/utils/SerialTaskQueue.h>
#include <ultrantor/utils/TaskQueue.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <future>
#include <iostream>
#include <mutex>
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

using ultrantor::ConcurrentTaskQueue;
using ultrantor::SerialTaskQueue;
using ultrantor::TaskQueueStoppedError;

void testNormalSyncOperation()
{
    ConcurrentTaskQueue queue(2, "ub11-normal");
    std::atomic<int> v{0};
    for (int i = 0; i < 50; ++i)
    {
        queue.syncTaskInQueue([&v]() { v.fetch_add(1, std::memory_order_relaxed); });
    }
    CHECK(v.load() == 50);
    std::cout << "[ub11] normal sync operation (50 tasks, 2 workers): done"
              << std::endl;
}

void testStopWithPendingSyncTasks()
{
    ConcurrentTaskQueue queue(1, "ub11-stop");

    std::mutex gateMutex;
    std::condition_variable gateCv;
    bool gateOpen = false;
    std::atomic<int> ranCount{0};
    std::atomic<int> stoppedCount{0};
    std::atomic<int> finished{0};

    std::mutex finishMutex;
    std::condition_variable finishCv;

    std::promise<void> gateStarted;
    queue.runTaskInQueue([&]() {
        gateStarted.set_value();
        std::unique_lock<std::mutex> lk(gateMutex);
        gateCv.wait(lk, [&gateOpen]() { return gateOpen; });
    });
    gateStarted.get_future().wait();

    constexpr int kSyncTasks = 100;
    std::vector<std::thread> threads;
    for (int i = 0; i < kSyncTasks; ++i)
    {
        threads.emplace_back([&]() {
            try
            {
                queue.syncTaskInQueue(
                    [&ranCount]() { ranCount.fetch_add(1, std::memory_order_relaxed); });
            }
            catch (const TaskQueueStoppedError &)
            {
                stoppedCount.fetch_add(1, std::memory_order_relaxed);
            }
            finished.fetch_add(1, std::memory_order_relaxed);
            finishCv.notify_all();
        });
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    {
        std::lock_guard<std::mutex> lk(gateMutex);
        gateOpen = true;
    }
    gateCv.notify_all();
    queue.stop();

    {
        std::unique_lock<std::mutex> lk(finishMutex);
        const bool ok = finishCv.wait_for(
            lk,
            std::chrono::seconds(20),
            [&]() { return finished.load() == kSyncTasks; });
        if (!ok)
        {
            std::cerr << "FAIL " << __FILE__ << ": sync waiters hung after "
                      << "stop() (pre-fix deadlock) — aborting" << std::endl;
            std::exit(1);
        }
    }
    for (auto &th : threads)
    {
        th.join();
    }

    const int resolved =
        ranCount.load() + stoppedCount.load();
    CHECK(resolved == kSyncTasks);
    CHECK(finished.load() == kSyncTasks);
    std::cout << "[ub11] stop with pending sync tasks (" << kSyncTasks
              << " waiters: " << ranCount.load() << " ran, "
              << stoppedCount.load() << " stopped): done" << std::endl;
}

void testSyncSubmissionRacingStop()
{
    ConcurrentTaskQueue queue(2, "ub11-race");
    std::atomic<int> resolved{0};
    std::atomic<bool> racersDone{false};
    std::vector<std::thread> racers;
    for (int t = 0; t < 4; ++t)
    {
        racers.emplace_back([&]() {
            for (int i = 0; i < 200 && !racersDone.load(); ++i)
            {
                try
                {
                    queue.syncTaskInQueue([]() {});
                }
                catch (const TaskQueueStoppedError &)
                {
                }
                resolved.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    queue.stop();
    racersDone.store(true);
    for (auto &th : racers)
    {
        th.join();
    }
    CHECK(resolved.load() > 0);
    std::cout << "[ub11] sync submissions racing stop() (" << resolved.load()
              << " resolved): done" << std::endl;
}

void testSyncAfterStopFailsFast()
{
    ConcurrentTaskQueue queue(1, "ub11-stopped");
    queue.stop();
    bool threw = false;
    try
    {
        queue.syncTaskInQueue([]() {});
    }
    catch (const TaskQueueStoppedError &)
    {
        threw = true;
    }
    CHECK(threw);
    std::cout << "[ub11] post-stop sync submission fails fast: done"
              << std::endl;
}

void testSerialTaskQueueGuards()
{
    {
        SerialTaskQueue queue("ub11-serial");
        std::atomic<int> v{0};
        queue.syncTaskInQueue([&v]() { v.fetch_add(1, std::memory_order_relaxed); });
        CHECK(v.load() == 1);
        queue.stop();
        CHECK(queue.isStopped());

        queue.runTaskInQueue([]() {});
        queue.runTaskInQueue(std::function<void()>([]() {}));
        bool threw = false;
        try
        {
            queue.syncTaskInQueue([]() {});
        }
        catch (const TaskQueueStoppedError &)
        {
            threw = true;
        }
        CHECK(threw);
    }
    {
        SerialTaskQueue queue("ub11-serial2");
        queue.stop();
        queue.stop();
        CHECK(queue.isStopped());
    }
    std::cout << "[ub11] SerialTaskQueue stop guards: done" << std::endl;
}

}

int main()
{
    testNormalSyncOperation();
    testStopWithPendingSyncTasks();
    testSyncSubmissionRacingStop();
    testSyncAfterStopFailsFast();
    testSerialTaskQueueGuards();
    if (g_failures != 0)
    {
        std::cerr << "phase_ub11_taskqueue_tests: " << g_failures
                  << " FAILURE(s)" << std::endl;
        return 1;
    }
    std::cout << "phase_ub11_taskqueue_tests: ALL PASS" << std::endl;
    return 0;
}