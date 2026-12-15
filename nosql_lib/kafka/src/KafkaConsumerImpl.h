#pragma once

#include "KafkaImplCommon.h"
#include <drogon/nosql/KafkaConsumer.h>
#include <ultrantor/net/EventLoop.h>
#include <ultrantor/utils/NonCopyable.h>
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
      public ultrantor::NonCopyable,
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
                      ultrantor::EventLoop *loop);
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
    // Batched event-loop delivery: pollOnce accumulates messages and
    // flushLoopBatch submits them to the loop as one task per burst
    // (instead of one queueInLoop wakeup per message). Queued-undelivered
    // count drives pause/resume backpressure on assigned partitions.
    void flushLoopBatch();
    void pauseAssignedIfBacklogged();
    void maybeResumeAssignedAfterBatch(size_t batchSize);
    void applyAssignmentPause(bool pause);
    kafka_internal::TopicPartitionListPtr buildStoredOffsetList();
    kafka_internal::TopicPartitionListPtr buildPartitionList(
        const std::vector<KafkaTopicPartition> &partitions);
    void reportError(const KafkaException &error);
    void closeConsumer();
    void handleRebalance(KafkaRebalanceEvent event,
                         const rd_kafka_topic_partition_list_t *partitions);

    kafka_internal::RdKafkaPtr rk_;
    ultrantor::EventLoop *loop_{nullptr};
    int pollTimeoutMs_{100};

    std::mutex mutex_;
    kafka_internal::OffsetWatermark offsets_;
    KafkaMessageCallback messageCallback_;
    KafkaRebalanceCallback rebalanceCallback_;
    KafkaExceptionCallback errorCallback_;

    std::mutex assignedMutex_;
    std::vector<KafkaTopicPartition> assignedPartitions_;
    std::mutex loopBatchMutex_;
    std::vector<KafkaMessage> loopBatch_;
    std::atomic<size_t> queuedUndelivered_{0};
    std::atomic<bool> backpressurePaused_{false};
    static constexpr size_t kLoopBatchSize = 128;
    static constexpr size_t kBackpressureHighWatermark = 10000;
    static constexpr size_t kBackpressureLowWatermark = 1000;

    std::thread pollThread_;
    std::shared_ptr<std::atomic<bool>> stopFlag_{
        std::make_shared<std::atomic<bool>>(false)};
    bool started_{false};
    bool stopped_{false};
    bool consumerClosed_{false};
};
}
}
