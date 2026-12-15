// Batch B4-2 M8 (NoSQL) tests: BoundedExecutor, Redis formatter/caps,
// Kafka offset watermark, Rabbit/Cluster/Sentinel defaults and lifecycle.
//
// Server-dependent sections are guarded by the same macros the library
// build defines (USE_REDIS / USE_KAFKA / USE_RABBITMQ) and use closed
// loopback ports, so no live server is required.

#include "../nosql_lib/BoundedExecutor.h"
#include <ultrantor/net/EventLoopThread.h>
#include <drogon/nosql/ClickHouseClient.h>
#include <drogon/nosql/ElasticsearchClient.h>
#include <drogon/nosql/KafkaProducer.h>
#include <drogon/nosql/MeilisearchClient.h>
#include <drogon/nosql/MilvusClient.h>
#include <drogon/nosql/QdrantClient.h>
#include <drogon/nosql/MongoClient.h>
#include <drogon/nosql/RabbitConsumer.h>
#include <drogon/nosql/RabbitProducer.h>
#include <drogon/nosql/RedisClusterClient.h>
#include <drogon/nosql/RedisSentinelClient.h>

#include <atomic>
#include <chrono>
#include <cstdarg>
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

using drogon::nosql::BoundedExecutor;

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

static void executorTests()
{
    // Basic execution.
    {
        BoundedExecutor executor(2, 16);
        std::atomic<int> counter{0};
        for (int i = 0; i < 8; ++i)
        {
            CHECK(executor.trySubmit(
                [&counter]() { counter.fetch_add(1); }));
        }
        CHECK(waitFor([&]() { return counter.load() == 8; }, 5000));
        CHECK(executor.workerCount() == 2);
        CHECK(executor.maxQueued() == 16);
    }

    // Overload: a full queue rejects instead of dropping silently.
    {
        BoundedExecutor executor(1, 2);
        std::atomic<bool> started{false};
        std::atomic<bool> release{false};
        std::atomic<int> ran{0};
        CHECK(executor.trySubmit([&]() {
            started.store(true);
            waitFor([&]() { return release.load(); }, 10000);
            ran.fetch_add(1);
        }));
        CHECK(waitFor([&]() { return started.load(); }, 5000));
        CHECK(executor.trySubmit([&]() { ran.fetch_add(1); }));
        CHECK(executor.trySubmit([&]() { ran.fetch_add(1); }));
        CHECK(!executor.trySubmit([&]() { ran.fetch_add(100); }));
        CHECK(executor.queuedCount() == 2);
        release.store(true);
        CHECK(waitFor([&]() { return ran.load() == 3; }, 5000));
    }

    // A throwing task does not kill the worker.
    {
        BoundedExecutor executor(1, 4);
        std::atomic<int> counter{0};
        CHECK(executor.trySubmit(
            []() { throw std::runtime_error("boom"); }));
        CHECK(executor.trySubmit([&]() { counter.fetch_add(1); }));
        CHECK(waitFor([&]() { return counter.load() == 1; }, 5000));
    }

    // Concurrent producers: no accepted task is lost.
    {
        BoundedExecutor executor(4, 100000);
        std::atomic<int> counter{0};
        std::vector<std::thread> producers;
        for (int t = 0; t < 4; ++t)
        {
            producers.emplace_back([&]() {
                for (int i = 0; i < 2000; ++i)
                {
                    executor.trySubmit(
                        [&counter]() { counter.fetch_add(1); });
                }
            });
        }
        for (auto &th : producers)
        {
            th.join();
        }
        CHECK(waitFor([&]() { return counter.load() == 8000; }, 10000));
    }

    // Shutdown discards still-queued work and rejects new submissions.
    {
        auto executor = std::make_shared<BoundedExecutor>(1, 4);
        std::atomic<bool> started{false};
        std::atomic<bool> release{false};
        std::atomic<int> queuedRan{0};
        CHECK(executor->trySubmit([&]() {
            started.store(true);
            waitFor([&]() { return release.load(); }, 10000);
        }));
        CHECK(waitFor([&]() { return started.load(); }, 5000));
        CHECK(executor->trySubmit([&]() { queuedRan.fetch_add(1); }));
        CHECK(executor->trySubmit([&]() { queuedRan.fetch_add(1); }));
        std::thread shutdownThread(
            [executor]() { executor->shutdown(); });
        CHECK(waitFor([&]() { return executor->stopped(); }, 5000));
        release.store(true);
        shutdownThread.join();
        CHECK(queuedRan.load() == 0);
        CHECK(!executor->trySubmit([&]() { queuedRan.fetch_add(1); }));
    }

    // Shared process-wide executor contract.
    {
        auto &shared = drogon::nosql::sharedBoundedExecutor();
        CHECK(shared.workerCount() >= 4 && shared.workerCount() <= 32);
        CHECK(shared.maxQueued() == 4096);
        std::promise<int> prom;
        auto fut = prom.get_future();
        CHECK(shared.trySubmit([&prom]() { prom.set_value(7); }));
        CHECK(fut.wait_for(std::chrono::seconds(5)) ==
              std::future_status::ready);
        CHECK(fut.get() == 7);
    }
}

#if defined(USE_REDIS)
#include "../nosql_lib/redis/src/RedisConnection.h"

static std::string formatVia(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    std::string out;
    try
    {
        drogon::nosql::RedisConnection::formatCommandInto(out, fmt, ap);
    }
    catch (...)
    {
        va_end(ap);
        throw;
    }
    va_end(ap);
    return out;
}

static void redisFormatterTests()
{
    using drogon::nosql::RedisConnection;
    CHECK(formatVia("PING") == "*1\r\n$4\r\nPING\r\n");
    CHECK(formatVia("SET %s %s", "k", "v") ==
          "*3\r\n$3\r\nSET\r\n$1\r\nk\r\n$1\r\nv\r\n");
    CHECK(formatVia("INCRBY %s %lld", "ctr", 42LL) ==
          "*3\r\n$6\r\nINCRBY\r\n$3\r\nctr\r\n$2\r\n42\r\n");
    CHECK(formatVia("SET user:%s %s", "7", "x") ==
          "*3\r\n$3\r\nSET\r\n$6\r\nuser:7\r\n$1\r\nx\r\n");
    CHECK(formatVia("ECHO 100%%") ==
          "*2\r\n$4\r\nECHO\r\n$4\r\n100%\r\n");
    {
        const std::string payload("a\0b", 3);
        std::string expected = "*3\r\n$3\r\nSET\r\n$1\r\nk\r\n$3\r\n";
        expected.append(payload);
        expected.append("\r\n");
        CHECK(formatVia("SET %s %b",
                        "k",
                        payload.data(),
                        payload.size()) == expected);
    }
    {
        bool threw = false;
        try
        {
            (void)formatVia("GET %q", "x");
        }
        catch (const drogon::nosql::RedisException &e)
        {
            threw = true;
            CHECK(e.code() == drogon::nosql::RedisErrorCode::kInternalError);
        }
        CHECK(threw);
    }
    {
        // Oversize formatted command: the measure pass counts the claimed
        // bulk length without reading it, so a short buffer is safe here.
        const char small = 'x';
        bool threw = false;
        try
        {
            (void)formatVia("SET %b",
                            &small,
                            static_cast<size_t>(600) * 1024 * 1024);
        }
        catch (const drogon::nosql::RedisException &e)
        {
            threw = true;
            CHECK(e.code() == drogon::nosql::RedisErrorCode::kTooLarge);
        }
        CHECK(threw);
    }
    CHECK(RedisConnection::kMaxFormattedCommandBytes == 512 * 1024 * 1024);
    CHECK(RedisConnection::kMaxBufferedTasks == 100000);
}
#endif // USE_REDIS

#if defined(USE_REDIS)
static void redisBufferedCapTests()
{
    using namespace drogon::nosql;
    auto client = RedisClient::newRedisClient(
        ultrantor::InetAddress("127.0.0.1", 6399), 1);
    // Raise limits to the hard ceilings so the buffered-TASK count
    // (not the Phase-1 sane byte defaults) is what rejects below.
    client->setPendingLimits(RedisConnection::kMaxBufferedTasks,
                             RedisConnection::kMaxBufferedBytes,
                             RedisConnection::kMaxFormattedCommandBytes);
    auto fullCount = std::make_shared<std::atomic<int>>(0);
    size_t submitted = 0;
    for (; submitted < 200000; ++submitted)
    {
        client->execCommandAsync(
            [](const RedisResult &) {},
            [fullCount](const RedisException &e) {
                if (e.code() == RedisErrorCode::kQueueFull)
                {
                    fullCount->fetch_add(1);
                }
            },
            "PING");
        if (fullCount->load() > 0)
        {
            break;
        }
    }
    CHECK(fullCount->load() >= 1);
    // First rejected submission is the one past the buffered-task cap.
    CHECK(submitted == RedisConnection::kMaxBufferedTasks);
}
#endif // USE_REDIS

#if defined(USE_KAFKA)
#include "../nosql_lib/kafka/src/KafkaImplCommon.h"

static void kafkaWatermarkTests()
{
    using drogon::nosql::kafka_internal::OffsetWatermark;
    OffsetWatermark wm;
    wm.recordHandled("t", 0, 5);
    CHECK(wm.committedNext("t", 0) == std::optional<int64_t>(6));
    // Gap at 6: a later success must not advance the commit point.
    wm.recordHandled("t", 0, 7);
    CHECK(wm.committedNext("t", 0) == std::optional<int64_t>(6));
    wm.recordHandled("t", 0, 6);
    CHECK(wm.committedNext("t", 0) == std::optional<int64_t>(8));
    // Duplicates / already-covered offsets are no-ops.
    wm.recordHandled("t", 0, 6);
    wm.recordHandled("t", 0, 5);
    CHECK(wm.committedNext("t", 0) == std::optional<int64_t>(8));
    // Partition isolation.
    CHECK(!wm.committedNext("t", 1).has_value());
    wm.recordHandled("t", 1, 100);
    CHECK(wm.committedNext("t", 1) == std::optional<int64_t>(101));
    // Revoke/seek prune.
    wm.eraseTopicPartition("t", 0);
    CHECK(!wm.committedNext("t", 0).has_value());
    wm.recordHandled("t", 0, 3);
    CHECK(wm.committedNext("t", 0) == std::optional<int64_t>(4));
    // Bounded ahead set: overflow successes are forgotten, not committed.
    OffsetWatermark wm2;
    wm2.recordHandled("t", 0, 0);
    const int64_t cap =
        static_cast<int64_t>(OffsetWatermark::kMaxAheadPerPartition);
    for (int64_t o = 2; o <= 1 + cap; ++o)
    {
        wm2.recordHandled("t", 0, o);
    }
    wm2.recordHandled("t", 0, 2 + cap); // dropped: ahead set is full
    wm2.recordHandled("t", 0, 1);
    CHECK(wm2.committedNext("t", 0) == std::optional<int64_t>(2 + cap));
}
#endif // USE_KAFKA

static void configDefaultTests()
{
    CHECK(drogon::nosql::RabbitProducerConfig{}.maxInFlight == 1000);
    CHECK(drogon::nosql::RabbitProducerConfig{}.maxQueuedBytes == 0);
    CHECK(drogon::nosql::RabbitProducerConfig{}.autoReconnect);
    CHECK(drogon::nosql::RabbitConsumerConfig{}.autoReconnect);
    CHECK(drogon::nosql::KafkaProducerConfig{}.maxInFlight == 0);
    CHECK(drogon::nosql::RedisClusterClient::Options{}
                  .slotsRefreshPeriodSeconds == 30.0);
    // Phase-1 sane defaults (were 0 = hard-cap ceilings).
    CHECK(drogon::nosql::RedisClusterClient::Options{}
                  .maxPendingCommands == 10000);
    CHECK(drogon::nosql::RedisClusterClient::Options{}.maxQueuedBytes ==
          16 * 1024 * 1024);
    CHECK(drogon::nosql::RedisClusterClient::Options{}.maxCommandBytes ==
          64 * 1024 * 1024);
    CHECK(drogon::nosql::RedisSentinelClient::Options{}
                  .rediscoveryPeriodSeconds == 30.0);
    CHECK(drogon::nosql::RedisSentinelClient::Options{}.maxPendingCommands ==
          10000);
    CHECK(drogon::nosql::RedisSentinelClient::Options{}
              .enableSwitchMasterWatch);
    CHECK(drogon::nosql::ClickHouseOptions{}.maxInFlight == 0);
    CHECK(drogon::nosql::ElasticsearchOptions{}.maxInFlight == 0);
    CHECK(drogon::nosql::MeilisearchOptions{}.maxInFlight == 0);
    CHECK(drogon::nosql::MilvusOptions{}.maxInFlight == 0);
    CHECK(drogon::nosql::QdrantOptions{}.maxInFlight == 0);
}

#if defined(USE_REDIS)
#include <hiredis/hiredis.h>

namespace
{
class FakeRedisClient : public drogon::nosql::RedisClient
{
  public:
    std::vector<std::string> seen;
    redisReply reply_{};

    void execCommandAsync(
        drogon::nosql::RedisResultCallback &&resultCallback,
        drogon::nosql::RedisExceptionCallback &&exceptionCallback,
        std::string command,
        ...) noexcept override
    {
        seen.push_back(command);
        if (command.find("FAILME") != std::string::npos)
        {
            if (exceptionCallback)
            {
                exceptionCallback(drogon::nosql::RedisException(
                    drogon::nosql::RedisErrorCode::kRedisError, "boom"));
            }
            return;
        }
        reply_.type = REDIS_REPLY_STATUS;
        reply_.str = const_cast<char *>("OK");
        reply_.len = 2;
        if (resultCallback)
        {
            resultCallback(drogon::nosql::RedisResult(&reply_));
        }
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
    void setTimeout(double) override
    {
    }
    void closeAll() override
    {
    }
};
} // namespace

static void redisBatchArgvTests()
{
    using drogon::nosql::RedisConnection;
    CHECK(RedisConnection::formatArgvCommand({}) == "*0\r\n");
    CHECK(RedisConnection::formatArgvCommand({"PING"}) ==
          "*1\r\n$4\r\nPING\r\n");
    CHECK(RedisConnection::formatArgvCommand({"SET", "k", "a b"}) ==
          "*3\r\n$3\r\nSET\r\n$1\r\nk\r\n$3\r\na b\r\n");
    {
        std::string expected = "*2\r\n$3\r\nSET\r\n$3\r\n";
        expected.append(std::string("x\0y", 3));
        expected.append("\r\n");
        CHECK(RedisConnection::formatArgvCommand(
                  {"SET", std::string("x\0y", 3)}) == expected);
    }
    CHECK(RedisConnection::clampLimit(0, 100) == 100);
    CHECK(RedisConnection::clampLimit(50, 100) == 50);
    CHECK(RedisConnection::clampLimit(200, 100) == 100);
}

static void redisBatchDefaultTests()
{
    using namespace drogon::nosql;
    FakeRedisClient client;
    std::vector<size_t> resultIdx;
    std::vector<size_t> errorIdx;
    std::vector<int> errorCodes;
    client.execCommandsBatch(
        {{"PING"}, {"FAILME"}, {"PING"}},
        [&resultIdx](size_t index, const RedisResult &) {
            resultIdx.push_back(index);
        },
        [&errorIdx, &errorCodes](size_t index, const RedisException &e) {
            errorIdx.push_back(index);
            errorCodes.push_back(static_cast<int>(e.code()));
        });
    CHECK(client.seen.size() == 2);
    CHECK(resultIdx.size() == 1 && resultIdx[0] == 0);
    CHECK(errorIdx.size() == 2 && errorIdx[0] == 1 && errorIdx[1] == 2);
    CHECK(errorCodes.size() == 2 &&
          errorCodes[0] == static_cast<int>(RedisErrorCode::kRedisError) &&
          errorCodes[1] == static_cast<int>(RedisErrorCode::kRedisError));
}

static void redisBatchDeadlineAndTunablesTests()
{
    using namespace drogon::nosql;
    auto client = RedisClient::newRedisClient(
        ultrantor::InetAddress("127.0.0.1", 6399), 1);
    {
        std::vector<size_t> errorIdx;
        client->execCommandsBatchWithDeadline(
            drogon::Deadline::after(std::chrono::milliseconds(-1)),
            {{"PING"}, {"PING"}, {"PING"}},
            [](size_t, const RedisResult &) {},
            [&errorIdx](size_t index, const RedisException &e) {
                CHECK(e.code() == RedisErrorCode::kTimeout);
                errorIdx.push_back(index);
            });
        CHECK(errorIdx.size() == 3 && errorIdx[0] == 0 && errorIdx[1] == 1 &&
              errorIdx[2] == 2);
    }
    {
        std::atomic<int> callbacks{0};
        client->execCommandsBatch(
            {},
            [&callbacks](size_t, const RedisResult &) {
                callbacks.fetch_add(1);
            },
            [&callbacks](size_t, const RedisException &) {
                callbacks.fetch_add(1);
            });
        CHECK(callbacks.load() == 0);
    }
    client->setPendingLimits(5, 0, 0);
    auto fullCount = std::make_shared<std::atomic<int>>(0);
    size_t submitted = 0;
    for (; submitted < 100; ++submitted)
    {
        client->execCommandAsync(
            [](const RedisResult &) {},
            [fullCount](const RedisException &e) {
                if (e.code() == RedisErrorCode::kQueueFull)
                {
                    fullCount->fetch_add(1);
                }
            },
            "PING");
        if (fullCount->load() > 0)
        {
            break;
        }
    }
    CHECK(fullCount->load() >= 1);
    CHECK(submitted == 5);
}
#endif // USE_REDIS

#if defined(USE_KAFKA)
static void kafkaFlushAsyncTests()
{
    drogon::nosql::KafkaProducerConfig config;
    config.brokers = "127.0.0.1:19092";
    auto producer = drogon::nosql::KafkaProducer::newKafkaProducer(config);
    std::promise<int> prom;
    auto fut = prom.get_future();
    producer->flushAsync(
        [&prom](int remaining) { prom.set_value(remaining); });
    CHECK(fut.wait_for(std::chrono::seconds(10)) ==
          std::future_status::ready);
    if (fut.wait_for(std::chrono::seconds(0)) ==
        std::future_status::ready)
    {
        CHECK(fut.get() == 0);
    }
}
#endif // USE_KAFKA

namespace
{
class FakeMongoClient : public drogon::nosql::MongoClient
{
  public:
    void ping(drogon::nosql::MongoResultCallback &&rcb,
              drogon::nosql::MongoExceptionCallback &&) override
    {
        if (rcb)
            rcb(drogon::nosql::MongoResult{});
    }
    void insertOne(const std::string &,
                   const std::string &,
                   const drogon::JsonValue &,
                   drogon::nosql::MongoResultCallback &&rcb,
                   drogon::nosql::MongoExceptionCallback &&) override
    {
        if (rcb)
            rcb(drogon::nosql::MongoResult{});
    }
    void find(const std::string &,
              const std::string &,
              const drogon::JsonValue &,
              drogon::nosql::MongoResultCallback &&,
              drogon::nosql::MongoExceptionCallback &&,
              size_t) override
    {
    }
    void findOne(const std::string &,
                 const std::string &,
                 const drogon::JsonValue &,
                 drogon::nosql::MongoResultCallback &&rcb,
                 drogon::nosql::MongoExceptionCallback &&) override
    {
        if (rcb)
            rcb(drogon::nosql::MongoResult{});
    }
    void find(const std::string &,
              const std::string &,
              const drogon::JsonValue &,
              drogon::nosql::MongoResultCallback &&rcb,
              drogon::nosql::MongoExceptionCallback &&,
              size_t,
              size_t,
              const drogon::JsonValue &) override
    {
        if (rcb)
        {
            rcb(drogon::nosql::MongoResult(
                std::vector<drogon::JsonValue>{drogon::JsonValue(11),
                                               drogon::JsonValue(22)}));
        }
    }
    void insertMany(const std::string &,
                    const std::string &,
                    const std::vector<drogon::JsonValue> &,
                    drogon::nosql::MongoResultCallback &&rcb,
                    drogon::nosql::MongoExceptionCallback &&) override
    {
        if (rcb)
            rcb(drogon::nosql::MongoResult{});
    }
    void updateOne(const std::string &,
                   const std::string &,
                   const drogon::JsonValue &,
                   const drogon::JsonValue &,
                   drogon::nosql::MongoResultCallback &&rcb,
                   drogon::nosql::MongoExceptionCallback &&,
                   bool) override
    {
        if (rcb)
            rcb(drogon::nosql::MongoResult{});
    }
    void updateMany(const std::string &,
                    const std::string &,
                    const drogon::JsonValue &,
                    const drogon::JsonValue &,
                    drogon::nosql::MongoResultCallback &&rcb,
                    drogon::nosql::MongoExceptionCallback &&,
                    bool) override
    {
        if (rcb)
            rcb(drogon::nosql::MongoResult{});
    }
    void deleteOne(const std::string &,
                   const std::string &,
                   const drogon::JsonValue &,
                   drogon::nosql::MongoResultCallback &&rcb,
                   drogon::nosql::MongoExceptionCallback &&) override
    {
        if (rcb)
            rcb(drogon::nosql::MongoResult{});
    }
    void deleteMany(const std::string &,
                    const std::string &,
                    const drogon::JsonValue &,
                    drogon::nosql::MongoResultCallback &&rcb,
                    drogon::nosql::MongoExceptionCallback &&) override
    {
        if (rcb)
            rcb(drogon::nosql::MongoResult{});
    }
};
} // namespace

static void mongoFindStreamDefaultTests()
{
    FakeMongoClient client;
    client.setMaxInFlight(4); // base no-op default must be harmless
    std::vector<int64_t> rows;
    bool gotResult = false;
    client.findStream("db",
                      "coll",
                      drogon::JsonValue(drogon::JsonValue::Type::Object),
                      1000,
                      0,
                      drogon::JsonValue(),
                      [&rows](const drogon::JsonValue &row) {
                          rows.push_back(row.asInt64());
                      },
                      [&gotResult](const drogon::nosql::MongoResult &r) {
                          gotResult = r.documents().size() == 2;
                      },
                      [](const drogon::nosql::MongoException &) {});
    CHECK(rows.size() == 2 && rows[0] == 11 && rows[1] == 22);
    CHECK(gotResult);
}

#if defined(USE_REDIS)
static void clusterSentinelLifecycleTests()
{
    using namespace drogon::nosql;
    {
        RedisClusterClient::Options options;
        options.slotsRefreshTimeoutSeconds = 0.2;
        options.slotsRefreshPeriodSeconds = 0.05;
        auto client = RedisClusterClient::newClusterClient(
            std::vector<ultrantor::InetAddress>{
                ultrantor::InetAddress("127.0.0.1", 6399)},
            options);
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        CHECK(client != nullptr);
        client.reset();
    }
    {
        RedisSentinelClient::Options options;
        options.discoveryTimeoutSeconds = 0.2;
        options.rediscoveryPeriodSeconds = 0.05;
        auto client = RedisSentinelClient::newSentinelClient(
            std::vector<ultrantor::InetAddress>{
                ultrantor::InetAddress("127.0.0.1", 26399)},
            "mymaster",
            options);
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        CHECK(client != nullptr);
        client.reset();
    }
    {
        // Watcher-disabled variant: lifecycle (thread absent) must also
        // construct and destruct cleanly against a closed sentinel port.
        RedisSentinelClient::Options options;
        options.discoveryTimeoutSeconds = 0.2;
        options.rediscoveryPeriodSeconds = 0.05;
        options.enableSwitchMasterWatch = false;
        auto client = RedisSentinelClient::newSentinelClient(
            std::vector<ultrantor::InetAddress>{
                ultrantor::InetAddress("127.0.0.1", 26399)},
            "mymaster",
            options);
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        CHECK(client != nullptr);
        client.reset();
    }
}
#endif // USE_REDIS

static void httpClientOverloadTests()
{
    // Saturate the shared executor, then verify a client reports overload
    // through its exception callback instead of spawning a thread. This
    // section must run last: it borrows every shared worker.
    auto &executor = drogon::nosql::sharedBoundedExecutor();
    std::atomic<bool> release{false};
    std::atomic<int> started{0};
    const size_t workers = executor.workerCount();
    for (size_t i = 0; i < workers; ++i)
    {
        CHECK(executor.trySubmit([&]() {
            started.fetch_add(1);
            waitFor([&]() { return release.load(); }, 30000);
        }));
    }
    CHECK(waitFor([&]() { return started.load() ==
                                 static_cast<int>(workers); },
                  5000));
    size_t queuedAccepted = 0;
    while (executor.trySubmit([]() {}) && queuedAccepted <=
                                             executor.maxQueued())
    {
        ++queuedAccepted;
    }
    CHECK(queuedAccepted == executor.maxQueued());

    ultrantor::EventLoopThread elt{"m8-overload-test"};
    elt.run();
    drogon::nosql::ClickHouseOptions options;
    options.loop = elt.getLoop();
    auto client = drogon::nosql::ClickHouseClient::newClickHouseClient(
        "http://127.0.0.1:18123", options);
    std::promise<drogon::nosql::ClickHouseErrorCode> prom;
    auto fut = prom.get_future();
    client->ping(
        [](const drogon::nosql::ClickHouseResult &) {},
        [&prom](const drogon::nosql::ClickHouseException &e) {
            prom.set_value(e.code());
        });
    const bool ready =
        fut.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    CHECK(ready);
    if (ready)
    {
        CHECK(fut.get() == drogon::nosql::ClickHouseErrorCode::kOverloaded);
    }
    release.store(true);
    CHECK(waitFor([&]() { return executor.queuedCount() == 0; }, 10000));
}

int main()
{
    try
    {
        executorTests();
        configDefaultTests();
        mongoFindStreamDefaultTests();
#if defined(USE_REDIS)
        redisFormatterTests();
        redisBufferedCapTests();
        redisBatchArgvTests();
        redisBatchDefaultTests();
        redisBatchDeadlineAndTunablesTests();
        clusterSentinelLifecycleTests();
#endif
#if defined(USE_KAFKA)
        kafkaWatermarkTests();
        kafkaFlushAsyncTests();
#endif
        httpClientOverloadTests();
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
    std::cout << "phase_b42_m8_tests: " << (g_checks - g_failures) << "/"
              << g_checks << " checks passed";
    if (g_failures > 0)
        std::cout << " (" << g_failures << " FAILED)";
    std::cout << "\n";
    return g_failures == 0 ? 0 : 1;
}
