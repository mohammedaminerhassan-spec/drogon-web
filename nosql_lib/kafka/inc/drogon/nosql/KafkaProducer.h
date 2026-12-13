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
    std::map<std::string, std::string> extra;
};

using KafkaStatsCallback = std::function<void(const std::string &json)>;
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
    // Deadline-aware produce. An already-expired deadline fails
    // through the exception callback without enqueueing. A deadline
    // that expires after enqueue is not enforced per-message here:
    // delivery timing on an in-flight message is governed by the
    // librdkafka configuration (message.timeout.ms), which this
    // wrapper deliberately does not rewrite for all messages.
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
    // Flush bounded by the deadline instead of an explicit timeout:
    // flushes with whatever time remains (0 when already expired).
    // Returns the number of messages still unflushed, like flush().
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

    virtual ~KafkaProducer() = default;
};

using KafkaProducerPtr = std::shared_ptr<KafkaProducer>;
}
}
