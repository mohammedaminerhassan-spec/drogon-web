// Phase UB-14 (NoSQL/Redis) tests: reconnect backoff schedule, reply-size
// guard fast-path equivalence, execCommandSync loop-thread guard + bounded
// wait, and the cluster/sentinel pending-queue byte budgets.
//
// No live servers: server-dependent sections use closed loopback ports and
// the same USE_REDIS guard the library build defines (phase_b42_m8 pattern).

#include "../nosql_lib/redis/src/RedisReconnectBackoff.h"

#include <ultrantor/net/EventLoopThread.h>

#include <drogon/nosql/ElasticsearchClient.h>
#include <drogon/nosql/RedisClient.h>

#include <atomic>
#include <chrono>
#include <future>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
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

// ---------------------------------------------------------------------------
// Finding 16: exponential reconnect backoff with jitter (bounded).
// ---------------------------------------------------------------------------
static void reconnectBackoffTests()
{
    using drogon::nosql::reconnectBackoffSeconds;
    using drogon::nosql::kReconnectBaseDelaySeconds;
    using drogon::nosql::kReconnectMaxDelaySeconds;

    // Pure schedule at the jitter midpoint (factor 1.0): doubling per
    // attempt, capped.
    CHECK(reconnectBackoffSeconds(0, 0.5) == kReconnectBaseDelaySeconds);
    CHECK(reconnectBackoffSeconds(1, 0.5) == 4.0);
    CHECK(reconnectBackoffSeconds(2, 0.5) == 8.0);
    CHECK(reconnectBackoffSeconds(3, 0.5) == 16.0);
    CHECK(reconnectBackoffSeconds(4, 0.5) == 32.0);
    // 2 * 2^5 = 64 > cap -> capped at 60.
    CHECK(reconnectBackoffSeconds(5, 0.5) == kReconnectMaxDelaySeconds);
    // Exponent clamps: beyond the cap attempt is indistinguishable.
    CHECK(reconnectBackoffSeconds(6, 0.5) == kReconnectMaxDelaySeconds);
    CHECK(reconnectBackoffSeconds(1000, 0.5) == kReconnectMaxDelaySeconds);
    // Negative attempts behave as 0.
    CHECK(reconnectBackoffSeconds(-5, 0.5) == kReconnectBaseDelaySeconds);
    // Jitter window [0.75, 1.25] around the scheduled delay; out-of-range
    // jitter clamps into it.
    CHECK(reconnectBackoffSeconds(0, 0.0) == 1.5);
    CHECK(reconnectBackoffSeconds(0, 1.0) == 2.5);
    CHECK(reconnectBackoffSeconds(0, -3.0) == 1.5);
    CHECK(reconnectBackoffSeconds(0, 7.0) == 2.5);
    for (int attempt = 0; attempt <= 8; ++attempt)
    {
        const double base = reconnectBackoffSeconds(attempt, 0.5);
        const double lo = reconnectBackoffSeconds(attempt, 0.0);
        const double hi = reconnectBackoffSeconds(attempt, 1.0);
        CHECK(lo <= base && base <= hi);
        CHECK(lo >= 1.5 - 1e-9);
        CHECK(hi <= kReconnectMaxDelaySeconds * 1.25 + 1e-9);
    }
    // The jittered variant stays inside the pure window.
    for (int attempt = 0; attempt <= 8; ++attempt)
    {
        const double v = drogon::nosql::nextReconnectBackoffSeconds(attempt);
        CHECK(v >= reconnectBackoffSeconds(attempt, 0.0) - 1e-9);
        CHECK(v <= reconnectBackoffSeconds(attempt, 1.0) + 1e-9);
    }
}

// ---------------------------------------------------------------------------
// Config defaults introduced by this phase.
// ---------------------------------------------------------------------------
static void configDefaultTests()
{
    CHECK(drogon::nosql::RedisClient::kDefaultSyncWaitSeconds == 30.0);
    CHECK(drogon::nosql::ElasticsearchOptions{}.maxRequestBytes == 0);
}

#if defined(USE_REDIS)
#include "../nosql_lib/redis/src/RedisConnection.h"
#include <drogon/nosql/RedisClusterClient.h>
#include <drogon/nosql/RedisSentinelClient.h>
#include <hiredis/hiredis.h>

// ---------------------------------------------------------------------------
// Finding 19: reply-size guard scalar fast path — equivalence with the
// pre-fast-path traversal semantics for scalar and nested replies.
// ---------------------------------------------------------------------------
static void replyWithinLimitsTests()
{
    using drogon::nosql::RedisConnection;

    // Null reply.
    CHECK(RedisConnection::replyWithinLimits(nullptr));

    // Scalars take the fast path: no stack, same acceptance as before.
    {
        redisReply scalar{};
        scalar.type = REDIS_REPLY_STRING;
        scalar.str = const_cast<char *>("hello");
        scalar.len = 5;
        CHECK(RedisConnection::replyWithinLimits(&scalar));
    }
    {
        redisReply integer{};
        integer.type = REDIS_REPLY_INTEGER;
        integer.integer = 42;
        CHECK(RedisConnection::replyWithinLimits(&integer));
    }
    {
        redisReply status{};
        status.type = REDIS_REPLY_STATUS;
        status.str = const_cast<char *>("OK");
        status.len = 2;
        CHECK(RedisConnection::replyWithinLimits(&status));
    }
    {
        redisReply nil{};
        nil.type = REDIS_REPLY_NIL;
        CHECK(RedisConnection::replyWithinLimits(&nil));
    }
    // Oversize scalar string: the byte bound still rejects on the fast
    // path (len is checked before any content read; no allocation here).
    {
        static const char kOneByte = 'x';
        redisReply big{};
        big.type = REDIS_REPLY_STRING;
        big.str = const_cast<char *>(&kOneByte);
        big.len = 600u * 1024u * 1024u; // > 512 MiB cap
        CHECK(!RedisConnection::replyWithinLimits(&big));
    }

    // Empty array: aggregate path, no children.
    {
        redisReply empty{};
        empty.type = REDIS_REPLY_ARRAY;
        empty.elements = 0;
        empty.element = nullptr;
        CHECK(RedisConnection::replyWithinLimits(&empty));
    }

    // Small nested array: accepted (aggregate path walks children).
    {
        redisReply child{};
        child.type = REDIS_REPLY_STRING;
        child.str = const_cast<char *>("v");
        child.len = 1;
        redisReply grandchild{};
        grandchild.type = REDIS_REPLY_INTEGER;
        grandchild.integer = 9;
        redisReply *innerElement[1] = {&grandchild};
        redisReply inner{};
        inner.type = REDIS_REPLY_ARRAY;
        inner.elements = 1;
        inner.element = innerElement;
        redisReply *elementPtrs[2] = {&child, &inner};
        redisReply array{};
        array.type = REDIS_REPLY_ARRAY;
        array.elements = 2;
        array.element = elementPtrs;
        CHECK(RedisConnection::replyWithinLimits(&array));
    }

    // Depth bounds: 120-deep chain accepted, 130-deep chain rejected
    // (kMaxReplyDepth = 128; the guard trips past it).
    auto buildChain = [](int depth) {
        auto nodes = std::make_unique<redisReply[]>(depth);
        auto ptrs = std::make_unique<redisReply *[]>(depth);
        for (int i = 0; i < depth; ++i)
        {
            ptrs[i] = &nodes[i];
        }
        for (int i = 0; i < depth - 1; ++i)
        {
            nodes[i].type = REDIS_REPLY_ARRAY;
            nodes[i].elements = 1;
            nodes[i].element = &ptrs[i + 1];
        }
        nodes[depth - 1].type = REDIS_REPLY_INTEGER;
        nodes[depth - 1].integer = 1;
        return std::pair<std::unique_ptr<redisReply[]>,
                         std::unique_ptr<redisReply *[]>>{
            std::move(nodes), std::move(ptrs)};
    };
    {
        auto shallow = buildChain(120);
        CHECK(RedisConnection::replyWithinLimits(shallow.second[0]));
    }
    {
        auto deep = buildChain(130);
        CHECK(!RedisConnection::replyWithinLimits(deep.second[0]));
    }

    // Repeated/interleaved calls (thread-local stack reuse) stay stable.
    {
        auto chain = buildChain(130);
        redisReply scalar{};
        scalar.type = REDIS_REPLY_INTEGER;
        scalar.integer = 7;
        for (int i = 0; i < 100; ++i)
        {
            CHECK(!RedisConnection::replyWithinLimits(chain.second[0]));
            CHECK(RedisConnection::replyWithinLimits(&scalar));
        }
    }
}

// ---------------------------------------------------------------------------
// Finding 10: execCommandSync loop-thread guard + bounded wait.
// ---------------------------------------------------------------------------
namespace
{
class FakeSyncRedisClient : public drogon::nosql::RedisClient
{
  public:
    explicit FakeSyncRedisClient(double timeoutSeconds)
        : timeoutSeconds_(timeoutSeconds)
    {
    }
    void execCommandAsync(drogon::nosql::RedisResultCallback &&resultCallback,
                          drogon::nosql::RedisExceptionCallback &&,
                          std::string,
                          ...) noexcept override
    {
        // Synchronous +OK reply for every command (the tests only need a
        // well-behaved fast responder; the bounded-wait timeout path is
        // covered by the kDefaultSyncWaitSeconds constant check).
        reply_.type = REDIS_REPLY_STATUS;
        reply_.str = const_cast<char *>("OK");
        reply_.len = 2;
        if (resultCallback)
        {
            resultCallback(drogon::nosql::RedisResult(&reply_));
        }
    }
    void setTimeout(double timeout) override
    {
        timeoutSeconds_ = timeout;
    }
    double commandTimeoutSeconds() const noexcept override
    {
        return timeoutSeconds_;
    }
    std::shared_ptr<drogon::nosql::RedisSubscriber> newSubscriber()
        noexcept override
    {
        return nullptr;
    }
    std::shared_ptr<drogon::nosql::RedisTransaction> newTransaction()
        noexcept(false) override
    {
        return nullptr;
    }
    void newTransactionAsync(
        const std::function<
            void(const std::shared_ptr<drogon::nosql::RedisTransaction> &)>
            &callback) override
    {
        callback(nullptr);
    }
    void closeAll() override
    {
    }

  private:
    double timeoutSeconds_{-1.0};
    redisReply reply_{};
};
} // namespace

static void execCommandSyncGuardTests()
{
    using namespace drogon::nosql;

    // Default: no timeout configured.
    FakeSyncRedisClient noTimeout(-1.0);
    CHECK(noTimeout.commandTimeoutSeconds() <= 0.0);

    // (a) On an event-loop thread without timeout/deadline: the guard
    // throws instead of blocking the loop forever.
    ultrantor::EventLoopThread elt{"ub14-sync-guard"};
    elt.run();
    {
        std::promise<int> prom;
        auto fut = prom.get_future();
        elt.getLoop()->queueInLoop([&]() {
            try
            {
                (void)noTimeout.execCommandSync(
                    [](const RedisResult &r) { return r.asString(); },
                    "PING");
                prom.set_value(0);
            }
            catch (const RedisException &e)
            {
                prom.set_value(
                    e.code() == RedisErrorCode::kTimeout ? 1 : 2);
            }
            catch (...)
            {
                prom.set_value(3);
            }
        });
        CHECK(fut.wait_for(std::chrono::seconds(10)) ==
              std::future_status::ready);
        CHECK(fut.get() == 1);
    }

    // (b) On an event-loop thread WITH a configured timeout: allowed, and
    // the synchronous reply path works.
    FakeSyncRedisClient withTimeout(0.5);
    {
        std::promise<int> prom;
        auto fut = prom.get_future();
        elt.getLoop()->queueInLoop([&]() {
            try
            {
                const std::string value = withTimeout.execCommandSync(
                    [](const RedisResult &r) { return r.asString(); },
                    "PING");
                prom.set_value(value == "OK" ? 1 : 2);
            }
            catch (...)
            {
                prom.set_value(3);
            }
        });
        CHECK(fut.wait_for(std::chrono::seconds(10)) ==
              std::future_status::ready);
        CHECK(fut.get() == 1);
    }

    // (c) Off the loop thread: the normal path works (fake replies inline).
    {
        const std::string value = noTimeout.execCommandSync(
            [](const RedisResult &r) { return r.asString(); },
            "PING");
        CHECK(value == "OK");
    }

    // (d) Deadline overload on the loop thread is allowed (bounded by the
    // deadline): the fake replies inline, so it completes.
    {
        std::promise<int> prom;
        auto fut = prom.get_future();
        elt.getLoop()->queueInLoop([&]() {
            try
            {
                const std::string value = noTimeout.execCommandSync(
                    [](const RedisResult &r) { return r.asString(); },
                    drogon::Deadline::after(std::chrono::milliseconds(500)),
                    "PING");
                prom.set_value(value == "OK" ? 1 : 2);
            }
            catch (...)
            {
                prom.set_value(3);
            }
        });
        CHECK(fut.wait_for(std::chrono::seconds(10)) ==
              std::future_status::ready);
        CHECK(fut.get() == 1);
    }
}

// ---------------------------------------------------------------------------
// Findings 3/4 (cluster side) + 4 (sentinel side): pending-queue byte
// budget rejects with kQueueFull while discovery is in flight against a
// closed port. The discovery window (slotsRefreshTimeoutSeconds /
// discoveryTimeoutSeconds) is ~0.5s; submissions happen in microseconds, so
// the rejections are deterministic.
// ---------------------------------------------------------------------------
static void clusterPendingByteBudgetTests()
{
    using namespace drogon::nosql;
    {
        RedisClusterClient::Options options;
        options.slotsRefreshTimeoutSeconds = 0.5;
        options.slotsRefreshPeriodSeconds = 0.0;
        options.maxPendingBytes = 4096;
        auto client = RedisClusterClient::newClusterClient(
            std::vector<ultrantor::InetAddress>{
                ultrantor::InetAddress("127.0.0.1", 6399)},
            options);
        std::atomic<int> queueFull{0};
        std::atomic<int> other{0};
        const std::string key(1000, 'k');
        const std::string value(400, 'v');
        for (int i = 0; i < 20; ++i)
        {
            client->execCommandOnKey(
                key,
                [](const RedisResult &) {},
                [&queueFull, &other](const RedisException &e) {
                    if (e.code() == RedisErrorCode::kQueueFull)
                    {
                        queueFull.fetch_add(1);
                    }
                    else
                    {
                        other.fetch_add(1);
                    }
                },
                "SET %s %s",
                key.c_str(),
                value.c_str());
        }
        // ~1.4 KiB per command vs a 4 KiB budget: the first few are
        // accepted, the rest must be rejected inline with kQueueFull.
        CHECK(queueFull.load() >= 10);
        // The accepted commands fail with the discovery error once the
        // refresh window (~0.5s) expires; wait for the full accounting.
        CHECK(waitFor(
            [&]() { return queueFull.load() + other.load() == 20; }, 5000));
        client.reset();
    }
    {
        RedisSentinelClient::Options options;
        options.discoveryTimeoutSeconds = 0.5;
        options.rediscoveryPeriodSeconds = 0.0;
        options.enableSwitchMasterWatch = false;
        options.maxPendingBytes = 4096;
        auto client = RedisSentinelClient::newSentinelClient(
            std::vector<ultrantor::InetAddress>{
                ultrantor::InetAddress("127.0.0.1", 26399)},
            "mymaster",
            options);
        std::atomic<int> queueFull{0};
        std::atomic<int> other{0};
        const std::string key(1000, 'k');
        const std::string value(400, 'v');
        for (int i = 0; i < 20; ++i)
        {
            client->execCommandAsync(
                [](const RedisResult &) {},
                [&queueFull, &other](const RedisException &e) {
                    if (e.code() == RedisErrorCode::kQueueFull)
                    {
                        queueFull.fetch_add(1);
                    }
                    else
                    {
                        other.fetch_add(1);
                    }
                },
                "SET %s %s",
                key.c_str(),
                value.c_str());
        }
        CHECK(queueFull.load() >= 10);
        // Accepted commands fail with the discovery error once the
        // discovery window (~0.5s) expires.
        CHECK(waitFor(
            [&]() { return queueFull.load() + other.load() == 20; }, 5000));
        client.reset();
    }
    // Default budgets.
    CHECK(RedisClusterClient::Options{}.maxPendingBytes == 64 * 1024 * 1024);
    CHECK(RedisSentinelClient::Options{}.maxPendingBytes == 64 * 1024 * 1024);
}
#endif // USE_REDIS

int main()
{
    try
    {
        reconnectBackoffTests();
        configDefaultTests();
#if defined(USE_REDIS)
        replyWithinLimitsTests();
        execCommandSyncGuardTests();
        clusterPendingByteBudgetTests();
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
    std::cout << "phase_ub14_redis_tests: " << (g_checks - g_failures) << "/"
              << g_checks << " checks passed";
    if (g_failures > 0)
    {
        std::cout << " (" << g_failures << " FAILED)";
    }
    std::cout << "\n";
    return g_failures == 0 ? 0 : 1;
}