// phase_ub10_eventloop_tests.cc — standalone suite for the net-core
// audit fixes (UB-10 batch) in ultrantor::EventLoop:
//   - quit() before loop() is latched (loop() must not undo it),
//   - resetAfterFork() drains the parent's queued closures (ring,
//     spill deque, post-iteration vector, on-quit queue),
//   - EventLoop construct/destruct cycles leak no fds (the timerfd
//     is closed directly when the loop is stopped instead of being
//     queued onto a loop that never runs it again).
//
// Standalone executable (own int main()); auto-registered by the
// parent CMake glob for phase3_tests/phase_ub*_tests.cc.
// Style mirrors phase_b42_m1_tests.cc (CHECK macro + runSection).

#include <ultrantor/net/EventLoop.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <iostream>
#include <thread>

#if defined(__linux__)
#include <dirent.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond)                                                     \
    do                                                                  \
    {                                                                   \
        ++g_checks;                                                     \
        if (!(cond))                                                    \
        {                                                               \
            ++g_failures;                                               \
            std::cerr << "FAIL phase_ub10_eventloop " << __FILE__ << ":" \
                      << __LINE__ << "  " << #cond << "\n";             \
        }                                                               \
    } while (0)

namespace
{

template <typename Fn>
void runSection(const char *name, Fn &&fn)
{
    try
    {
        fn();
    }
    catch (const std::exception &e)
    {
        ++g_checks;
        ++g_failures;
        std::cerr << "FAIL phase_ub10_eventloop section " << name
                  << " threw: " << e.what() << "\n";
    }
    catch (...)
    {
        ++g_checks;
        ++g_failures;
        std::cerr << "FAIL phase_ub10_eventloop section " << name
                  << " threw unknown exception\n";
    }
}

// Bounded wait for an atomic flag set by another thread. Returns true
// when the flag was observed; false on timeout (the caller decides how
// to fail — this is a wait mechanism, never a timing assertion: the
// success path completes in milliseconds).
bool waitFlag(const std::atomic<bool> &flag, int timeoutMs)
{
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline)
    {
        if (flag.load(std::memory_order_acquire))
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return flag.load(std::memory_order_acquire);
}

void quitBeforeStartIsLatched()
{
    // quit() before the first loop() must survive loop()'s fresh-start
    // quit_ reset: the loop has to return immediately instead of
    // running forever. Bounded wait + rescue quit so a regression
    // fails the check instead of hanging the suite.
    ultrantor::EventLoop *loopPtr = nullptr;
    std::atomic<bool> threadStarted{false};
    std::atomic<bool> loopReturned{false};
    std::thread th([&]() {
        ultrantor::EventLoop loop;
        loopPtr = &loop;
        threadStarted.store(true, std::memory_order_release);
        loop.quit(); // pre-start quit (latched)
        loop.loop(); // must return promptly
        loopReturned.store(true, std::memory_order_release);
    });
    CHECK(waitFlag(threadStarted, 5000));
    CHECK(waitFlag(loopReturned, 10000));
    if (!loopReturned.load(std::memory_order_acquire) && loopPtr != nullptr)
    {
        // Regression path: the loop ignored the pre-start quit and is
        // still running. Quit it so the join below completes, then the
        // CHECK above reports the failure.
        loopPtr->quit();
        waitFlag(loopReturned, 5000);
    }
    th.join();
    CHECK(loopReturned.load(std::memory_order_acquire));
}

void quitWhileRunningThenRestartRunsFresh()
{
    // Regression guard for the latch: a quit issued WHILE the loop is
    // running must not latch, so a subsequent loop() on the same
    // object starts fresh (the marker must run).
    std::atomic<int> markerRuns{0};
    std::thread th([&]() {
        ultrantor::EventLoop loop;
        // First run: quit from within the loop (looping_ == true, so
        // no latch may be set).
        loop.runAfter(0.01, [&loop]() { loop.quit(); });
        loop.loop();
        // Second run: must not inherit the first run's quit state.
        loop.runAfter(0.01, [&]() {
            ++markerRuns;
            loop.quit();
        });
        loop.loop();
    });
    th.join();
    CHECK(markerRuns.load() == 1);
}

#if defined(__linux__)
void resetAfterForkDrainsParentQueues()
{
    // The child inherits every closure the parent queued but did not
    // run: the BoundedMpmcQueue ring, the overflow spill deque, the
    // post-iteration vector and the on-quit queue. The parent's
    // threads/objects behind the captures do not exist in the child,
    // so resetAfterFork must DROP them. The child exits 42 only if
    // none of the inherited closures ran; 43 means a queued closure
    // fired, 99 means the on-quit closure survived.
    ultrantor::EventLoop loop;
    std::atomic<int> ran{0};
    std::atomic<int> postRan{0};
    const int kTasks = 5000; // > ring capacity (1024): exercises the
                             // spill deque as well as the ring
    for (int i = 0; i < kTasks; ++i)
        loop.queueInLoop([&ran]() { ++ran; });
    loop.queuePostIteration([&postRan]() { ++postRan; });
    loop.runOnQuit([]() { ::_exit(99); });

    const pid_t pid = ::fork();
    CHECK(pid >= 0);
    if (pid == 0)
    {
        ::alarm(10);
        loop.resetAfterFork();
        // The child's own work must still function: the timer fires,
        // quits the loop so loop()'s exit path runs the on-quit
        // drain, and the verdict is reported after loop() returns.
        // Exit codes: 42 = clean; 43 = a parent ring/spill/post-
        // iteration closure ran; 99 = the parent on-quit closure
        // survived the drain (loop()'s exit drain fires it); 44 =
        // loop() returned without the timer ever firing.
        bool timerFired = false;
        loop.runAfter(0.05, [&]() {
            timerFired = true;
            loop.quit();
        });
        loop.loop();
        if (!timerFired)
            ::_exit(44);
        ::_exit((ran.load() == 0 && postRan.load() == 0) ? 42 : 43);
    }
    int status = 0;
    CHECK(::waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 42);
}

std::size_t countOpenFds()
{
    std::size_t count = 0;
    DIR *dir = ::opendir("/proc/self/fd");
    if (dir == nullptr)
        return static_cast<std::size_t>(-1);
    while (::readdir(dir) != nullptr)
        ++count;
    ::closedir(dir);
    // Includes "." and "..": a constant baseline, irrelevant to the
    // delta this test asserts on.
    return count;
}

void eventLoopFdHygiene()
{
    // Constructing and destroying never-started EventLoops must close
    // every fd they created (wakeup eventfd, poller fd, timerfd).
    // ~TimerQueue used to queue its teardown on the loop; with a
    // stopped loop the closure never ran, leaking the timerfd (and
    // pinning the channel) on every cycle. 25 cycles leak 25 fds on
    // the old code — far above any noise.
    const std::size_t before = countOpenFds();
    CHECK(before != static_cast<std::size_t>(-1));
    if (before == static_cast<std::size_t>(-1))
        return;
    for (int i = 0; i < 25; ++i)
    {
        ultrantor::EventLoop loop; // never started
    }
    const std::size_t after = countOpenFds();
    CHECK(after == before);
}
#endif

} // namespace

int main()
{
    runSection("quitBeforeStartIsLatched", quitBeforeStartIsLatched);
    runSection("quitWhileRunningThenRestartRunsFresh",
               quitWhileRunningThenRestartRunsFresh);
#if defined(__linux__)
    runSection("resetAfterForkDrainsParentQueues",
               resetAfterForkDrainsParentQueues);
    runSection("eventLoopFdHygiene", eventLoopFdHygiene);
#endif
    std::cout << "phase_ub10_eventloop: " << g_checks << " checks, "
              << g_failures << " failures\n";
    return g_failures == 0 ? 0 : 1;
}