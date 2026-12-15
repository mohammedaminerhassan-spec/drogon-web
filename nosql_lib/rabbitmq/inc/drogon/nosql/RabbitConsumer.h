#pragma once

#include <drogon/exports.h>
#include <drogon/nosql/RabbitException.h>
#include <drogon/nosql/RabbitResult.h>
#include <cstdint>
#include <map>
#include <memory>
#include <string>

namespace ultrantor
{
class EventLoop;
}

namespace drogon
{
namespace nosql
{
struct RabbitConsumerConfig
{
    RabbitConnectionConfig connection;
    std::string queue;
    uint16_t prefetchCount{10};
    std::string consumerTag;

    bool autoDeclare{false};
    bool declareDurable{true};
    bool declareExclusive{false};
    bool declareAutoDelete{false};
    std::map<std::string, RabbitHeaderValue> declareArguments;
    bool bindToExchange{false};
    std::string exchange;
    RabbitExchangeType exchangeType{RabbitExchangeType::kTopic};
    bool exchangeDurable{true};
    std::string routingKey;
    bool ackOnCallbackSuccess{false};
    bool requeueOnCallbackThrow{true};
    // Reconnect with bounded backoff after connection loss (default).
    // false restores the pre-reconnect terminal behavior on socket errors.
    bool autoReconnect{true};

    int pollTimeoutMs{100};
};
class DROGON_EXPORT RabbitConsumer
{
  public:
    static std::shared_ptr<RabbitConsumer> newRabbitConsumer(
        const RabbitConsumerConfig &config,
        ultrantor::EventLoop *loop = nullptr);
    virtual void start(RabbitMessageCallback &&callback) = 0;
    virtual void stop() = 0;
    virtual void ack(const RabbitMessage &message) = 0;
    virtual void ack(uint64_t deliveryTag) = 0;
    virtual void nack(const RabbitMessage &message,
                      bool requeue = true,
                      bool multiple = false) = 0;
    virtual void nack(uint64_t deliveryTag,
                      bool requeue = true,
                      bool multiple = false) = 0;
    virtual void reject(const RabbitMessage &message,
                        bool requeue = true) = 0;
    virtual void setPrefetchCount(uint16_t prefetchCount) = 0;
    virtual RabbitQueueDeclareResponse declareQueue(
        const std::string &name,
        bool durable = true,
        bool exclusive = false,
        bool autoDelete = false,
        const std::map<std::string, RabbitHeaderValue> &arguments = {}) = 0;
    virtual void declareExchange(const std::string &name,
                                 RabbitExchangeType type,
                                 bool durable = true,
                                 bool autoDelete = false,
                                 bool internal = false) = 0;
    virtual void bindQueue(const std::string &queue,
                           const std::string &exchange,
                           const std::string &routingKey) = 0;
    virtual void setErrorCallback(RabbitExceptionCallback callback) = 0;

    virtual ~RabbitConsumer() = default;
};

using RabbitConsumerPtr = std::shared_ptr<RabbitConsumer>;
}
}
