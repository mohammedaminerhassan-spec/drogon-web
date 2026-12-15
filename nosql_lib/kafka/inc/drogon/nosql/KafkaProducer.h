#pragma once

#include <drogon/exports.h>
#include <drogon/utils/Deadline.h>
#include <drogon/nosql/KafkaException.h>
#include <drogon/nosql/KafkaResult.h>
#include <chrono>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <string_view>

namespace drogon
{
namespace nosql
{
struct KafkaProducerConfig
{
    std::string brokers;
    std::string clientId{"drogon-kafka-producer"};
    int acks{-1};
    std::string compression{"none"};
    int lingerMs{0};
    int flushTimeoutMs{5000};
    int statisticsIntervalMs{0};
    // Per-producer in-flight (produced-but-undelivered) bound; 0 means only
    // librdkafka's own queue limits apply (tune via extra
    // "queue.buffering.max.messages").
    size_t maxInFlight{0};
    std::map<std::string, std::string> extra;
};

using KafkaStatsCallback = std::function<void(const std::string &json)>;
// Invoked once with the number of messages still unflushed when the flush
// finished (0 = fully flushed), or -1 when the flush could not be queued.
using KafkaFlushCallback = std::function<void(int remaining)>;
class DROGON_EXPORT KafkaProducer
{
  public:
    static std::shared_ptr<KafkaProducer> newKafkaProducer(
        const KafkaProducerConfig &config);

    virtual void produce(
        const std::string &topic,
        std::string_view key,
        std::string_view value,
        const std::map<std::string, std::string> &headers,
        KafkaResultCallback &&resultCallback,
        KafkaExceptionCallback &&exceptionCallback) = 0;

    void produce(const std::string &topic,
                 std::string_view key,
                 std::string_view value,
                 KafkaResultCallback &&resultCallback,
                 KafkaExceptionCallback &&exceptionCallback)
    {
        produce(topic, key, value, {}, std::move(resultCallback),
                std::move(exceptionCallback));
    }
    void produceWithDeadline(
        Deadline deadline,
        const std::string &topic,
        std::string_view key,
        std::string_view value,
        const std::map<std::string, std::string> &headers,
        KafkaResultCallback &&resultCallback,
        KafkaExceptionCallback &&exceptionCallback)
    {
        if (!deadline.isNone() && deadline.expired())
        {
            if (exceptionCallback)
            {
                exceptionCallback(KafkaException(
                    KafkaErrorCode::kTimeout,
                    "deadline exceeded before produce"));
            }
            return;
        }
        produce(topic,
                key,
                value,
                headers,
                std::move(resultCallback),
                std::move(exceptionCallback));
    }
    virtual int flush(int timeoutMs) = 0;
    int flushWithDeadline(const Deadline &deadline)
    {
        if (deadline.isNone())
        {
            return flush((std::numeric_limits<int>::max)());
        }
        if (deadline.expired())
        {
            return flush(0);
        }
        auto remainingMs = std::chrono::duration_cast<
            std::chrono::milliseconds>(deadline.remaining());
        if (remainingMs.count() > (std::numeric_limits<int>::max)())
        {
            return flush((std::numeric_limits<int>::max)());
        }
        if (remainingMs.count() < 0)
        {
            return flush(0);
        }
        return flush(static_cast<int>(remainingMs.count()));
    }
    virtual void setStatsCallback(KafkaStatsCallback callback) = 0;
    // Asynchronous flush: the callback fires (on a worker thread) with the
    // remaining unflushed message count, or -1 if the flush could not be
    // queued. The default implementation wraps the blocking flush() on the
    // shared bounded executor; KafkaProducerImpl overrides it with a
    // non-blocking rd_kafka_flush(0) poll loop.
    virtual void flushAsync(KafkaFlushCallback callback);

    virtual ~KafkaProducer() = default;
};

using KafkaProducerPtr = std::shared_ptr<KafkaProducer>;
}
}
