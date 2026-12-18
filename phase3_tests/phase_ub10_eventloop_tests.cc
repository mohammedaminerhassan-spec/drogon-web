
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
    ultrantor::EventLoop *loopPtr = nullptr;
    std::atomic<bool> threadStarted{false};
    std::atomic<bool> loopReturned{false};
    std::thread th([&]() {
        ultrantor::EventLoop loop;
        loopPtr = &loop;
        threadStarted.store(true, std::memory_order_release);
        loop.quit();
        loop.loop();
        loopReturned.store(true, std::memory_order_release);
    });
    CHECK(waitFlag(threadStarted, 5000));
    CHECK(waitFlag(loopReturned, 10000));
    if (!loopReturned.load(std::memory_order_acquire) && loopPtr != nullptr)
    {
        loopPtr->quit();
        waitFlag(loopReturned, 5000);
    }
    th.join();
    CHECK(loopReturned.load(std::memory_order_acquire));
}

void quitWhileRunningThenRestartRunsFresh()
{
    std::atomic<int> markerRuns{0};
    std::thread th([&]() {
        ultrantor::EventLoop loop;
        loop.runAfter(0.01, [&loop]() { loop.quit(); });
        loop.loop();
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
    ultrantor::EventLoop loop;
    std::atomic<int> ran{0};
    std::atomic<int> postRan{0};
    const int kTasks = 5000;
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
    return count;
}

void eventLoopFdHygiene()
{
    const std::size_t before = countOpenFds();
    CHECK(before != static_cast<std::size_t>(-1));
    if (before == static_cast<std::size_t>(-1))
        return;
    for (int i = 0; i < 25; ++i)
    {
        ultrantor::EventLoop loop;
    }
    const std::size_t after = countOpenFds();
    CHECK(after == before);
}
#endif

}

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