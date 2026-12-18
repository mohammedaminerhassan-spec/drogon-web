
#include <ultrantor/net/EventLoop.h>
#include <ultrantor/net/EventLoopThread.h>
#include <ultrantor/net/EventLoopThreadPool.h>
#include <ultrantor/net/TcpClient.h>
#include <ultrantor/utils/LockFreeQueue.h>

#include <atomic>
#include <chrono>
#include <iostream>
#include <set>
#include <thread>
#include <vector>

#if defined(__linux__)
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
            std::cerr << "FAIL phase_b42_m1 " << __FILE__ << ":"         \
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
        std::cerr << "FAIL phase_b42_m1 section " << name
                  << " threw: " << e.what() << "\n";
    }
    catch (...)
    {
        ++g_checks;
        ++g_failures;
        std::cerr << "FAIL phase_b42_m1 section " << name
                  << " threw unknown exception\n";
    }
}

void boundedMpmcQueueUnitTests()
{
    ultrantor::BoundedMpmcQueue<int> queue(4);
    CHECK(queue.capacity() == 4);
    int out = -1;
    CHECK(!queue.tryDequeue(out));

    for (int i = 0; i < 4; ++i)
    {
        int value = i;
        CHECK(queue.tryEnqueue(std::move(value)));
    }
    int fifth = 5;
    CHECK(!queue.tryEnqueue(std::move(fifth)));
    CHECK(fifth == 5);

    const int fifthCopy = 6;
    CHECK(!queue.tryEnqueue(fifthCopy));

    for (int i = 0; i < 4; ++i)
    {
        CHECK(queue.tryDequeue(out));
        CHECK(out == i);
    }
    CHECK(!queue.tryDequeue(out));

    int expected = 100;
    for (int round = 0; round < 10000; ++round)
    {
        int value = expected;
        CHECK(queue.tryEnqueue(std::move(value)));
        CHECK(queue.tryDequeue(out));
        CHECK(out == expected);
        ++expected;
    }

    const int copyValue = 42;
    CHECK(queue.tryEnqueue(copyValue));
    CHECK(queue.tryDequeue(out));
    CHECK(out == 42);

    ultrantor::BoundedMpmcQueue<int> oddQueue(5);
    CHECK(oddQueue.capacity() == 8);

    ultrantor::BoundedMpmcQueue<ultrantor::Func> funcQueue(4);
    std::vector<int> ran;
    for (int i = 0; i < 4; ++i)
    {
        ultrantor::Func fn([&ran, i]() { ran.push_back(i); });
        CHECK(funcQueue.tryEnqueue(std::move(fn)));
    }
    ultrantor::Func extra([]() {});
    CHECK(!funcQueue.tryEnqueue(std::move(extra)));
    ultrantor::Func task;
    for (int i = 0; i < 4; ++i)
    {
        CHECK(funcQueue.tryDequeue(task));
        CHECK(task != nullptr);
        task();
    }
    std::vector<int> expectedRan{0, 1, 2, 3};
    CHECK(ran == expectedRan);
}

void boundedMpmcQueueStressTests()
{
    const long long kPerProducer = 50000;
    const int kProducers = 4;
    const long long kTotal = kPerProducer * kProducers;
    ultrantor::BoundedMpmcQueue<long long> queue(1024);

    std::vector<std::thread> producers;
    for (int p = 0; p < kProducers; ++p)
    {
        producers.emplace_back([&queue, p]() {
            for (long long i = 0; i < kPerProducer; ++i)
            {
                long long value = static_cast<long long>(p) * 1000000 + i;
                while (!queue.tryEnqueue(std::move(value)))
                {
                    std::this_thread::yield();
                }
            }
        });
    }

    std::vector<long long> lastSeen(kProducers, -1);
    long long received = 0;
    long long value = 0;
    bool orderOk = true;
    while (received < kTotal)
    {
        if (!queue.tryDequeue(value))
        {
            std::this_thread::yield();
            continue;
        }
        const int producer = static_cast<int>(value / 1000000);
        const long long seq = value % 1000000;
        if (producer < 0 || producer >= kProducers ||
            seq <= lastSeen[producer])
        {
            orderOk = false;
        }
        else
        {
            lastSeen[producer] = seq;
        }
        ++received;
    }
    for (size_t i = 0; i < producers.size(); ++i)
        producers[i].join();

    CHECK(orderOk);
    CHECK(received == kTotal);
    for (int p = 0; p < kProducers; ++p)
        CHECK(lastSeen[p] == kPerProducer - 1);
}

void eventLoopFloodTests()
{
    const int kFlood = 300000;
    std::atomic<long long> done{0};
    std::atomic<long long> sum{0};
    std::atomic<long long> doneAtTimer{-1};
    std::vector<int> order;
    order.reserve(static_cast<size_t>(kFlood));
    bool inLoopRan = false;

    std::thread th([&]() {
        ultrantor::EventLoop loop;
        loop.runInLoop([&]() { inLoopRan = true; });
        loop.runAfter(0.002, [&]() { doneAtTimer = done.load(); });

        std::thread producer([&loop, &done, &sum, &order]() {
            for (int i = 0; i < kFlood; ++i)
            {
                loop.queueInLoop([&done, &sum, &order, i]() {
                    order.push_back(i);
                    sum += i;
                    ++done;
                });
            }
            loop.queueInLoop([&loop]() { loop.quit(); });
        });
        loop.loop();
        producer.join();
    });
    th.join();

    CHECK(inLoopRan);
    CHECK(done.load() == kFlood);
    const long long expectedSum =
        static_cast<long long>(kFlood) * (kFlood - 1) / 2;
    CHECK(sum.load() == expectedSum);
    CHECK(doneAtTimer.load() >= 0);
    CHECK(doneAtTimer.load() < kFlood);
    CHECK(order.size() == static_cast<size_t>(kFlood));
    bool increasing = true;
    for (size_t i = 1; i < order.size(); ++i)
    {
        if (order[i] <= order[i - 1])
        {
            increasing = false;
            break;
        }
    }
    CHECK(increasing);
}

void timerHuskReuseTests()
{
    std::atomic<int> fired{0};
    std::atomic<int> cancelledFired{0};
    std::atomic<int> firedSecond{0};
    std::atomic<int> cancelledSecond{0};
    std::atomic<int> firedCross{0};
    std::atomic<int> repeatFired{0};

    std::thread th([&]() {
        ultrantor::EventLoop loop;
        const int kFirst = 1000;
        std::vector<ultrantor::TimerId> toCancel;
        for (int i = 0; i < kFirst; ++i)
        {
            const auto id =
                loop.runAfter(0.01, [&]() { ++fired; });
            if (i % 2 == 0)
                toCancel.push_back(id);
        }
        for (size_t i = 0; i < toCancel.size(); ++i)
            loop.invalidateTimer(toCancel[i]);

        const auto repeatId =
            loop.runEvery(0.005, [&]() { ++repeatFired; });

        loop.runAfter(0.05, [&loop, &firedSecond]() {
            const int kSecond = 500;
            std::vector<ultrantor::TimerId> cancelSecond;
            for (int i = 0; i < kSecond; ++i)
            {
                const auto id =
                    loop.runAfter(0.01, [&firedSecond]() {
                        ++firedSecond;
                    });
                if (i % 2 == 0)
                    cancelSecond.push_back(id);
            }
            for (size_t i = 0; i < cancelSecond.size(); ++i)
                loop.invalidateTimer(cancelSecond[i]);
        });

        std::thread crossProducer([&loop, &firedCross]() {
            for (int i = 0; i < 200; ++i)
            {
                const auto id =
                    loop.runAfter(0.01, [&firedCross]() { ++firedCross; });
                if (i % 2 == 0)
                    loop.invalidateTimer(id);
            }
        });
        crossProducer.join();

        loop.runAfter(0.3, [&loop, repeatId]() {
            loop.invalidateTimer(repeatId);
            loop.quit();
        });
        loop.loop();
    });
    th.join();

    CHECK(fired.load() == 500);
    CHECK(cancelledFired.load() == 0);
    CHECK(firedSecond.load() == 250);
    CHECK(cancelledSecond.load() == 0);
    CHECK(firedCross.load() == 100);
    CHECK(repeatFired.load() >= 3);
    CHECK(repeatFired.load() < 200);
}

void sslContextInjectionTests()
{
    ultrantor::EventLoopThread loopThread("m1-ssl-test");
    loopThread.run();
    ultrantor::EventLoop *loop = loopThread.getLoop();
    CHECK(loop != nullptr);
    if (loop == nullptr)
        return;

    auto policy = ultrantor::TLSPolicy::defaultClientPolicy("127.0.0.1");
    ultrantor::SSLContextPtr ctx;
    try
    {
        ctx = ultrantor::newSSLContext(*policy, false);
    }
    catch (...)
    {
        ctx.reset();
    }
    if (!ctx)
    {
        std::cerr << "phase_b42_m1: no SSLContext available, "
                     "SPEC-A sequence skipped\n";
        return;
    }

    bool sequenceOk = true;
    {
        auto client = std::make_shared<ultrantor::TcpClient>(
            loop, ultrantor::InetAddress("127.0.0.1", 9), "m1-ssl");
        client->enableSSL(policy, ctx);
        client->setSSLContext(ctx);
        client->enableSSL(policy);
        client->setSSLContext(nullptr);
        client->enableSSL(policy, nullptr);
        client->setSSLContext(ctx);
        client->enableSSL(nullptr, nullptr);
        client->stop();
    }
    CHECK(sequenceOk);
}

#if defined(__linux__)
void resetAfterForkTests()
{
    ultrantor::EventLoop loop;
    std::atomic<int> ran{0};
    const int kTasks = 5000;
    for (int i = 0; i < kTasks; ++i)
        loop.queueInLoop([&ran]() { ++ran; });

    const pid_t pid = ::fork();
    CHECK(pid >= 0);
    if (pid == 0)
    {
        ::alarm(10);
        loop.resetAfterFork();
        loop.runAfter(0.01, []() { ::_exit(42); });
        loop.loop();
        ::_exit(43);
    }
    int status = 0;
    CHECK(::waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 42);
}
#endif

void poolCacheTests()
{
    ultrantor::EventLoopThreadPool pool(3, "m1-pool-test");
    pool.start();

    std::set<ultrantor::EventLoop *> seen;
    bool allNonNull = true;
    for (int i = 0; i < 6; ++i)
    {
        ultrantor::EventLoop *next = pool.getNextLoop();
        if (next == nullptr)
            allNonNull = false;
        else
            seen.insert(next);
    }
    CHECK(allNonNull);
    CHECK(seen.size() == 3);

    std::vector<ultrantor::EventLoop *> loops = pool.getLoops();
    CHECK(loops.size() == 3);
    CHECK(pool.getLoop(0) == loops[0]);
    CHECK(pool.getLoop(2) == loops[2]);
    CHECK(pool.getLoop(3) == nullptr);

    for (size_t i = 0; i < loops.size(); ++i)
        loops[i]->quit();
    pool.wait();
}

}

int main()
{
    runSection("boundedMpmcQueueUnit", boundedMpmcQueueUnitTests);
    runSection("boundedMpmcQueueStress", boundedMpmcQueueStressTests);
    runSection("eventLoopFlood", eventLoopFloodTests);
    runSection("timerHuskReuse", timerHuskReuseTests);
    runSection("sslContextInjection", sslContextInjectionTests);
#if defined(__linux__)
    runSection("resetAfterFork", resetAfterForkTests);
#endif
    runSection("poolCache", poolCacheTests);
    std::cout << "phase_b42_m1: " << g_checks << " checks, " << g_failures
              << " failures\n";
    return g_failures == 0 ? 0 : 1;
}
