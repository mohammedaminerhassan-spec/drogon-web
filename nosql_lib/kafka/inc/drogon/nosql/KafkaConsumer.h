#pragma once

#include <drogon/exports.h>
#include <drogon/utils/Deadline.h>
#include <drogon/nosql/KafkaException.h>
#include <drogon/nosql/KafkaResult.h>
#include <chrono>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace trantor
{
class EventLoop;
}

namespace drogon
{
namespace nosql
{
struct KafkaConsumerConfig
{
    std::string brokers;
    std::string clientId{"drogon-kafka-consumer"};
    std::string groupId;
    bool autoCommit{false};
    std::string autoOffsetReset{"latest"};
    bool enablePartitionEof{false};
    int pollTimeoutMs{100};
    std::map<std::string, std::string> extra;
};
class DROGON_EXPORT KafkaConsumer
{
  public:
    static std::shared_ptr<KafkaConsumer> newKafkaConsumer(
        const KafkaConsumerConfig &config,
        trantor::EventLoop *loop = nullptr);
    virtual void subscribe(const std::vector<std::string> &topics) = 0;
    virtual void start(KafkaMessageCallback &&callback) = 0;
    virtual void stop() = 0;
    virtual void commit() = 0;
    virtual void commit(const KafkaMessage &message) = 0;
    virtual void asyncCommit() = 0;
    virtual void seek(const std::string &topic,
                      int32_t partition,
                      int64_t offset,
                      int timeoutMs = 5000) = 0;
    // seek() bounded by a deadline instead of an explicit timeout.
    // An already-expired deadline seeks with a 0 ms timeout.
    void seekWithDeadline(const std::string &topic,
                          int32_t partition,
                          int64_t offset,
                          const Deadline &deadline)
    {
        if (deadline.isNone())
        {
            seek(topic,
                 partition,
                 offset,
                 (std::numeric_limits<int>::max)());
            return;
        }
        if (deadline.expired())
        {
            seek(topic, partition, offset, 0);
            return;
        }
        auto remainingMs = std::chrono::duration_cast<
            std::chrono::milliseconds>(deadline.remaining());
        if (remainingMs.count() > (std::numeric_limits<int>::max)())
        {
            seek(topic,
                 partition,
                 offset,
                 (std::numeric_limits<int>::max)());
            return;
        }
        if (remainingMs.count() < 0)
        {
            seek(topic, partition, offset, 0);
            return;
        }
        seek(topic, partition, offset, static_cast<int>(remainingMs.count()));
    }
    virtual void pause(const std::string &topic, int32_t partition) = 0;
    virtual void resume(const std::string &topic, int32_t partition) = 0;
    virtual void setRebalanceCallback(
        KafkaRebalanceCallback callback) = 0;
    virtual void setErrorCallback(KafkaExceptionCallback callback) = 0;

    virtual ~KafkaConsumer() = default;
};

using KafkaConsumerPtr = std::shared_ptr<KafkaConsumer>;
}
}
