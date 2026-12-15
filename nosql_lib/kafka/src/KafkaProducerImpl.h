#pragma once

#include "KafkaImplCommon.h"
#include <drogon/nosql/KafkaProducer.h>
#include <ultrantor/utils/NonCopyable.h>
#include <atomic>
#include <iterator>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>

namespace drogon
{
namespace nosql
{
class KafkaProducerImpl final
    : public KafkaProducer,
      public ultrantor::NonCopyable,
      public std::enable_shared_from_this<KafkaProducerImpl>
{
  public:
    explicit KafkaProducerImpl(const KafkaProducerConfig &config);
    ~KafkaProducerImpl() override;

    void produce(const std::string &topic,
                 std::string_view key,
                 std::string_view value,
                 const std::map<std::string, std::string> &headers,
                 KafkaResultCallback &&resultCallback,
                 KafkaExceptionCallback &&exceptionCallback) override;
    int flush(int timeoutMs) override;
    void flushAsync(KafkaFlushCallback callback) override;
    void setStatsCallback(KafkaStatsCallback callback) override;
    void startPollThread();

  private:
    struct Pending
    {
        KafkaResultCallback resultCallback;
        KafkaExceptionCallback exceptionCallback;
    };

    // Handle pins the topic against cache eviction (which needs the
    // unique lock) for as long as the caller is inside producev.
    struct TopicHandle
    {
        rd_kafka_topic_t *topic{nullptr};
        std::shared_lock<std::shared_mutex> lock;
    };
    static constexpr size_t kMaxCachedTopics = 1024;
    TopicHandle topicFor(const std::string &topic);
    // Returns true when an event was handled.
    bool pollOnce(int timeoutMs);
    void handleEvent(rd_kafka_event_t *event);
    void handleDelivery(const rd_kafka_message_t *message);

    kafka_internal::RdKafkaPtr rk_;
    rd_kafka_queue_t *queue_{nullptr};
    // Bounded topic cache: topicOrder_ front is least-recently-used.
    // Eviction destroys the librdkafka topic object, but only while no
    // messages are in flight.
    std::map<std::string,
             std::pair<rd_kafka_topic_t *,
                       std::list<std::string>::iterator>>
        topics_;
    std::list<std::string> topicOrder_;
    std::shared_mutex topicsMutex_;
    std::mutex statsMutex_;
    KafkaStatsCallback statsCallback_;
    std::thread pollThread_;
    std::shared_ptr<std::atomic<bool>> stopPoll_{
        std::make_shared<std::atomic<bool>>(false)};
    std::atomic<bool> closed_{false};
    int flushTimeoutMs_{5000};
    size_t maxInFlight_{0};
    std::atomic<int64_t> inFlight_{0};
};
}
}
