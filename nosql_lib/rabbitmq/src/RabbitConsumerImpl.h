#pragma once

#include "RabbitImplCommon.h"
#include <drogon/nosql/RabbitConsumer.h>
#include <ultrantor/net/EventLoop.h>
#include <ultrantor/utils/NonCopyable.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <future>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <unordered_set>

namespace drogon
{
namespace nosql
{
class RabbitConsumerImpl final
    : public RabbitConsumer,
      public ultrantor::NonCopyable,
      public std::enable_shared_from_this<RabbitConsumerImpl>
{
  public:
    RabbitConsumerImpl(const RabbitConsumerConfig &config,
                       ultrantor::EventLoop *loop);
    ~RabbitConsumerImpl() override;

    void start(RabbitMessageCallback &&callback) override;
    void stop() override;
    void ack(const RabbitMessage &message) override;
    void ack(uint64_t deliveryTag) override;
    void nack(const RabbitMessage &message,
              bool requeue,
              bool multiple) override;
    void nack(uint64_t deliveryTag, bool requeue, bool multiple) override;
    void reject(const RabbitMessage &message, bool requeue) override;
    void setPrefetchCount(uint16_t prefetchCount) override;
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
    void bindQueue(const std::string &queue,
                   const std::string &exchange,
                   const std::string &routingKey) override;
    void setErrorCallback(RabbitExceptionCallback callback) override;

  private:
    static constexpr amqp_channel_t kConsumeChannel{1};

    enum class AckKind
    {
        kAck,
        kNack,
        kReject
    };
    struct AckRequest
    {
        AckKind kind{AckKind::kAck};
        uint64_t deliveryTag{0};
        bool multiple{false};
        bool requeue{true};
    };
    struct ControlJob
    {
        enum class Kind
        {
            kDeclareQueue,
            kDeclareExchange,
            kBindQueue,
            kQos
        };
        Kind kind{Kind::kQos};
        std::string name;
        bool durable{true};
        bool exclusive{false};
        bool autoDelete{false};
        bool internal{false};
        std::map<std::string, RabbitHeaderValue> arguments;
        std::string exchangeType;
        std::string exchange;
        std::string routingKey;
        uint16_t prefetchCount{0};

        std::promise<RabbitQueueDeclareResponse> queuePromise;
        std::promise<void> voidPromise;
        RabbitQueueDeclareResponse queueResult;
    };
    using ControlJobPtr = std::shared_ptr<ControlJob>;
    bool pollTick();
    bool reconnectTick();
    bool tryReconnectConsume();
    void markConnectionLost(const RabbitException &error);
    void setupConsumeOnConnection();
    void drainAckQueue();
    void drainControlQueue();
    bool enqueueControl(const ControlJobPtr &job);
    void failQueuedControlJobs(const RabbitException &error);
    void executeControlJob(const ControlJobPtr &job);
    void deliverMessage(RabbitMessage &&message);
    void enqueueAck(AckKind kind,
                    uint64_t deliveryTag,
                    bool multiple,
                    bool requeue);
    void reportError(const RabbitException &error);
    bool onPollThread() const;
    void markFatal();
    RabbitQueueDeclareResponse doDeclareQueue(
        const std::string &name,
        bool durable,
        bool exclusive,
        bool autoDelete,
        const std::map<std::string, RabbitHeaderValue> &arguments);
    void doDeclareExchange(const std::string &name,
                           const std::string &type,
                           bool durable,
                           bool autoDelete,
                           bool internal);
    void doBindQueue(const std::string &queue,
                     const std::string &exchange,
                     const std::string &routingKey);
    void doApplyQos(uint16_t prefetchCount);
    void closeConnectionFromOwner();

    RabbitConsumerConfig config_;
    rabbit_internal::RabbitConnection conn_;
    ultrantor::EventLoop *loop_{nullptr};

    std::mutex mutex_;
    RabbitMessageCallback messageCallback_;
    RabbitExceptionCallback errorCallback_;
    bool started_{false};
    bool stopped_{false};
    bool fatal_{false};
    uint16_t prefetch_{0};
    std::string consumerTag_;
    std::mutex ackMutex_;
    std::queue<AckRequest> ackQueue_;
    std::mutex controlMutex_;
    std::queue<ControlJobPtr> controlQueue_;
    bool controlClosed_{false};
    std::unordered_set<uint64_t> outstandingTags_;

    std::thread pollThread_;
    std::thread::id pollThreadId_{};
    std::shared_ptr<std::atomic<bool>> stopFlag_{
        std::make_shared<std::atomic<bool>>(false)};
    std::atomic<bool> reconnecting_{false};
    // Reconnect scheduling state, touched only by the poll thread.
    std::chrono::steady_clock::time_point nextRetryAt_{};
    int64_t reconnectBackoffMs_{100};
    std::atomic<bool> consuming_{false};
    std::atomic<bool> cancelRequested_{false};
    std::atomic<bool> connClosed_{false};
    std::atomic<bool> pollDetached_{false};
};
}
}
