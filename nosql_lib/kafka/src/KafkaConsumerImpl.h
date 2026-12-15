#pragma once

#include "KafkaImplCommon.h"
#include <drogon/nosql/KafkaConsumer.h>
#include <trantor/net/EventLoop.h>
#include <trantor/utils/NonCopyable.h>
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace drogon
{
namespace nosql
{
class KafkaConsumerImpl final
    : public KafkaConsumer,
      public trantor::NonCopyable,
      public std::enable_shared_from_this<KafkaConsumerImpl>
{
    friend void kafkaRebalanceTrampoline(
        rd_kafka_t *rk,
        rd_kafka_resp_err_t err,
        rd_kafka_topic_partition_list_t *partitions,
        void *opaque);
    friend void kafkaOffsetCommitTrampoline(
        rd_kafka_t *rk,
        rd_kafka_resp_err_t err,
        rd_kafka_topic_partition_list_t *partitions,
        void *opaque);

  public:
    KafkaConsumerImpl(const KafkaConsumerConfig &config,
                      trantor::EventLoop *loop);
    ~KafkaConsumerImpl() override;

    void subscribe(const std::vector<std::string> &topics) override;
    void start(KafkaMessageCallback &&callback) override;
    void stop() override;
    void commit() override;
    void commit(const KafkaMessage &message) override;
    void asyncCommit() override;
    void seek(const std::string &topic,
              int32_t partition,
              int64_t offset,
              int timeoutMs) override;
    void pause(const std::string &topic, int32_t partition) override;
    void resume(const std::string &topic, int32_t partition) override;
    void setRebalanceCallback(KafkaRebalanceCallback callback) override;
    void setErrorCallback(KafkaExceptionCallback callback) override;

  private:
    // Returns true when a message (data, EOF, or error) was consumed.
    bool pollOnce(int timeoutMs);
    kafka_internal::TopicPartitionListPtr buildStoredOffsetList();
    void reportError(const KafkaException &error);
    void closeConsumer();
    void handleRebalance(KafkaRebalanceEvent event,
                         const rd_kafka_topic_partition_list_t *partitions);

    kafka_internal::RdKafkaPtr rk_;
    trantor::EventLoop *loop_{nullptr};
    int pollTimeoutMs_{100};

    std::mutex mutex_;
    kafka_internal::OffsetWatermark offsets_;
    KafkaMessageCallback messageCallback_;
    KafkaRebalanceCallback rebalanceCallback_;
    KafkaExceptionCallback errorCallback_;

    std::thread pollThread_;
    std::shared_ptr<std::atomic<bool>> stopFlag_{
        std::make_shared<std::atomic<bool>>(false)};
    bool started_{false};
    bool stopped_{false};
    bool consumerClosed_{false};
};
}
}
