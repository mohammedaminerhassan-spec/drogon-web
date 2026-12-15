#pragma once

#include <drogon/exports.h>
#include <drogon/utils/Deadline.h>
#include <drogon/nosql/RabbitException.h>
#include <drogon/nosql/RabbitResult.h>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace drogon
{
namespace nosql
{
struct RabbitProducerConfig
{
    RabbitConnectionConfig connection;
    bool publisherConfirms{false};
    bool mandatory{false};
    bool autoMessageId{true};
    bool autoCorrelationId{false};
    // Finite by default so a stalled broker cannot grow the publish queue
    // without bound; publish() fails fast with kQueueFull at the limit.
    // Set to 0 to explicitly opt out (unbounded queueing).
    size_t maxInFlight{1000};
    // Queued body-bytes bound on top of maxInFlight; 0 = count bound only.
    size_t maxQueuedBytes{0};
    // Reconnect with bounded backoff after connection loss (default).
    // false restores the pre-reconnect terminal behavior: the first
    // connection failure kills the producer permanently.
    bool autoReconnect{true};
    int confirmTimeoutMs{0};
    int shutdownConfirmWaitMs{5000};
    int ioPollTimeoutMs{10};
};
struct RabbitPublishProperties
{
    std::optional<std::string> contentType;
    bool persistent{false};
    std::map<std::string, RabbitHeaderValue> headers;
    std::optional<std::string> messageId;
    std::optional<std::string> correlationId;
    std::optional<std::string> replyTo;
    std::optional<std::string> expiration;
    std::optional<std::string> type;
    std::optional<std::string> userId;
    std::optional<std::string> appId;
    int priority{-1};
    bool setTimestamp{false};
};
class DROGON_EXPORT RabbitProducer
{
  public:
    static std::shared_ptr<RabbitProducer> newRabbitProducer(
        const RabbitProducerConfig &config);
    virtual void publish(const std::string &exchange,
                         const std::string &routingKey,
                         std::string_view body,
                         const RabbitPublishProperties &properties,
                         RabbitPublishResultCallback &&resultCallback,
                         RabbitExceptionCallback &&exceptionCallback) = 0;
    void publish(const std::string &exchange,
                 const std::string &routingKey,
                 std::string_view body,
                 RabbitPublishResultCallback &&resultCallback,
                 RabbitExceptionCallback &&exceptionCallback)
    {
        publish(exchange, routingKey, body, RabbitPublishProperties{},
                std::move(resultCallback), std::move(exceptionCallback));
    }
    void publishWithDeadline(
        Deadline deadline,
        const std::string &exchange,
        const std::string &routingKey,
        std::string_view body,
        const RabbitPublishProperties &properties,
        RabbitPublishResultCallback &&resultCallback,
        RabbitExceptionCallback &&exceptionCallback)
    {
        if (!deadline.isNone() && deadline.expired())
        {
            if (exceptionCallback)
            {
                exceptionCallback(RabbitException(
                    RabbitErrorCode::kTimeout,
                    "deadline exceeded before publish"));
            }
            return;
        }
        publish(exchange,
                routingKey,
                body,
                properties,
                std::move(resultCallback),
                std::move(exceptionCallback));
    }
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
    virtual void declareExchange(const std::string &name,
                                 const std::string &type,
                                 bool durable = true,
                                 bool autoDelete = false,
                                 bool internal = false) = 0;
    virtual void bindQueue(const std::string &queue,
                           const std::string &exchange,
                           const std::string &routingKey) = 0;
    virtual void close() = 0;

    virtual ~RabbitProducer() = default;
};

using RabbitProducerPtr = std::shared_ptr<RabbitProducer>;
}
}
