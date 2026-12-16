#pragma once

#include "RabbitImplCommon.h"
#include <drogon/nosql/RabbitProducer.h>
#include <ultrantor/utils/NonCopyable.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <vector>

namespace drogon
{
namespace nosql
{
class RabbitProducerImpl final
    : public RabbitProducer,
      public ultrantor::NonCopyable,
      public std::enable_shared_from_this<RabbitProducerImpl>
{
  public:
    explicit RabbitProducerImpl(const RabbitProducerConfig &config);
    ~RabbitProducerImpl() override;

    void publish(const std::string &exchange,
                 const std::string &routingKey,
                 std::string_view body,
                 const RabbitPublishProperties &properties,
                 RabbitPublishResultCallback &&resultCallback,
                 RabbitExceptionCallback &&exceptionCallback) override;

    RabbitQueueDeclareResponse declareQueue(
        const std::string &name,
        bool durable,
        bool exclusive,
        bool autoDelete,
        const std::map<std::string, RabbitHeaderValue> &arguments) override;
    void declareExchange(const std::string &name,
                         RabbitExchangeType type,
                         bool durable,
                         bool autoDelete,
                         bool internal) override;
    void declareExchange(const std::string &name,
                         const std::string &type,
                         bool durable,
                         bool autoDelete,
                         bool internal) override;
    void bindQueue(const std::string &queue,
                   const std::string &exchange,
                   const std::string &routingKey) override;

    void close() override;
    void startIoThread();

  private:
    struct PublishJob
    {
        std::string exchange;
        std::string routingKey;
        std::string body;
        RabbitPublishProperties properties;
        RabbitPublishResultCallback resultCallback;
        RabbitExceptionCallback exceptionCallback;
        uint64_t sequenceNo{0};
        bool returned{false};
        int returnReplyCode{0};
        std::string returnReplyText;
        std::string returnExchange;
        std::string returnRoutingKey;
        std::chrono::steady_clock::time_point writtenAt{};
    };
    using PublishJobPtr = std::shared_ptr<PublishJob>;

    static constexpr amqp_channel_t kPublishChannel{1};
    bool ioTick();
    bool drainJobQueue();
    bool writeJob(const PublishJobPtr &job);
    bool pollConfirmFrame();
    // Idle-connection heartbeat maintenance for the publish-only mode
    // (publisherConfirms and mandatory both off): librabbitmq exchanges
    // AMQP heartbeat frames only from inside its frame-wait path, so a
    // connection that never reads is silently killed by the broker after
    // 2x heartbeatSeconds. Drives a zero-timeout frame wait each IO tick:
    // sends our heartbeat when due, consumes the broker's, and surfaces
    // broker-side channel/connection closes without waiting for the next
    // publish. Returns false only on connection loss (markConnectionLost()
    // already ran); AMQP_STATUS_HEARTBEAT_TIMEOUT is treated as loss.
    bool pollIdleHeartbeat();
    void handleAckFrame(const amqp_basic_ack_t *ack);
    void handleNackFrame(const amqp_basic_nack_t *nack);
    void handleReturnFrame(const amqp_basic_return_t *ret);
    void expireConfirms();
    void failAllPending(const RabbitException &error);
    void failQueuedJobs(const RabbitException &error);
    void completeWithResult(const PublishJobPtr &job, bool confirmed);
    void completeWithError(const PublishJobPtr &job,
                           const RabbitException &error);
    void markConnectionLost();
    bool tryReconnect();
    bool reconnectTick();
    rabbit_internal::RabbitConnection &acquireAdminConnection();
    RabbitQueueDeclareResponse declareQueueOnAdminConnection(
        const std::string &name,
        bool durable,
        bool exclusive,
        bool autoDelete,
        const std::map<std::string, RabbitHeaderValue> &arguments);
    void declareExchangeOnAdminConnection(const std::string &name,
                                          const std::string &type,
                                          bool durable,
                                          bool autoDelete,
                                          bool internal);
    void bindQueueOnAdminConnection(const std::string &queue,
                                    const std::string &exchange,
                                    const std::string &routingKey);

    RabbitProducerConfig config_;
    rabbit_internal::RabbitConnection conn_;
    std::mutex adminMutex_;
    rabbit_internal::RabbitConnection adminConn_;
    std::mutex queueMutex_;
    std::condition_variable queueCv_;
    std::deque<PublishJobPtr> jobQueue_;
    bool closeRequested_{false};
    std::atomic<bool> dead_{false};
    std::atomic<bool> reconnecting_{false};
    std::chrono::steady_clock::time_point nextRetryAt_{};
    int64_t reconnectBackoffMs_{100};
    std::atomic<int64_t> inFlight_{0};
    std::atomic<int64_t> queuedBytes_{0};
    std::map<uint64_t, PublishJobPtr> pending_;
    uint64_t nextSeqNo_{1};

    std::thread ioThread_;
    std::shared_ptr<std::atomic<bool>> stopIo_{
        std::make_shared<std::atomic<bool>>(false)};
    std::atomic<bool> closed_{false};
    std::atomic<int64_t> shutdownDeadlineMs_{0};
};
}
}
