// phase_ub12_jobqueue_tests.cc — standalone suite for the JobQueue
// lifecycle fix (UB-12 batch, finding #21c).
//
// Previously running_ was latched true by start() and never cleared, so
// JobQueue::running() reported true forever even after every worker had
// exited. The fix tracks live workers and clears running_ when the last
// one drains after stop(). This test exercises start() -> running(),
// then stop() -> running() eventually false (the drain), using only the
// public synchronous API.
//
// The in-memory dead-letter cap (#21a) and lease renewal (#21d) live
// behind the coroutine JobStore API (Task-returning enqueue/deadLetter);
// driving them needs a coroutine harness and is covered by the
// implementation review rather than this synchronous lifecycle test.

#include <drogon/jobs/JobQueue.h>
#include <ultrantor/net/EventLoopThread.h>

#include <chrono>
#include <iostream>
#include <memory>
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

using drogon::jobs::JobQueue;
using drogon::jobs::JobQueueConfig;
using drogon::jobs::MemoryJobStore;

void testRunningDrainsAfterStop()
{
    ultrantor::EventLoopThread loopThread("ub12-jobs");
    loopThread.run();
    ultrantor::EventLoop *loop = loopThread.getLoop();
    CHECK(loop != nullptr);
    if (loop == nullptr)
        return;

    auto store = std::make_shared<MemoryJobStore>();
    JobQueueConfig cfg;
    cfg.workerCount = 2;
    cfg.pollInterval = std::chrono::milliseconds(10);
    cfg.types = {"some-type"};

    {
        JobQueue queue(store, cfg, loop);
        // Not running before start().
        CHECK(!queue.running());

        queue.start();
        CHECK(queue.running());

        queue.stop();
        // Workers exit on the loop within a poll interval or two; the
        // last one to drain clears running_. Bounded poll, no hang.
        bool drained = false;
        for (int i = 0; i < 2000; ++i)
        {
            if (!queue.running())
            {
                drained = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        CHECK(drained);
        // queue destructs here (after drain), cleanly.
    }
    std::cout << "[ub12] jobqueue running() drains after stop: done"
              << std::endl;
}

}  // namespace

int main()
{
    testRunningDrainsAfterStop();
    if (g_failures != 0)
    {
        std::cerr << "phase_ub12_jobqueue_tests: " << g_failures
                  << " FAILURE(s)" << std::endl;
        return 1;
    }
    std::cout << "phase_ub12_jobqueue_tests: ALL PASS" << std::endl;
    return 0;
}