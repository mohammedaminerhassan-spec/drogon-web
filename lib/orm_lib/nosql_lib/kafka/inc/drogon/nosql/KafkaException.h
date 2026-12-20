#pragma once

#include <exception>
#include <functional>
#include <string>
#include <utility>

namespace drogon
{
namespace nosql
{
enum class KafkaErrorCode
{
    kNone = 0,
    kUnknown,
    kInvalidArgument,
    kConfigError,
    kConnection,
    kQueueFull,
    kMessageTooLarge,
    kUnknownTopic,
    kTimeout,
    kDeliveryError,
    kConsumerError,
    kSeekError,
    kInternalError
};
class KafkaException final : public std::exception
{
  public:
    const char *what() const noexcept override
    {
        return message_.data();
    }

    KafkaErrorCode code() const
    {
        return code_;
    }
    bool retryable() const noexcept
    {
        return retryable_;
    }

    KafkaException(KafkaErrorCode code, const std::string &message)
        : message_(message), code_(code)
    {
    }

    KafkaException(KafkaErrorCode code, std::string &&message)
        : message_(std::move(message)), code_(code)
    {
    }

    KafkaException(KafkaErrorCode code,
                   std::string message,
                   bool retryable)
        : message_(std::move(message)), code_(code), retryable_(retryable)
    {
    }

    KafkaException() = delete;

  private:
    std::string message_;
    KafkaErrorCode code_{KafkaErrorCode::kNone};
    bool retryable_{false};
};

using KafkaExceptionCallback = std::function<void(const KafkaException &)>;
}
}
