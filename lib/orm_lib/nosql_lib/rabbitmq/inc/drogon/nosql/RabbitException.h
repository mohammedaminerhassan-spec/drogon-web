#pragma once

#include <exception>
#include <functional>
#include <string>
#include <utility>

namespace drogon
{
namespace nosql
{
enum class RabbitErrorCode
{
    kNone = 0,
    kUnknown,
    kInvalidArgument,
    kConfigError,
    kConnection,
    kConnectionClosed,
    kChannelError,
    kTlsError,
    kTimeout,
    kConfirmTimeout,
    kNacked,
    kReturned,
    kNotFound,
    kAccessRefused,
    kPreconditionFailed,
    kQueueFull,
    kConsumerError,
    kInternalError
};
class RabbitException final : public std::exception
{
  public:
    const char *what() const noexcept override
    {
        return message_.data();
    }

    RabbitErrorCode code() const
    {
        return code_;
    }
    bool retryable() const noexcept
    {
        return retryable_;
    }

    RabbitException(RabbitErrorCode code, const std::string &message)
        : message_(message), code_(code)
    {
    }

    RabbitException(RabbitErrorCode code, std::string &&message)
        : message_(std::move(message)), code_(code)
    {
    }

    RabbitException(RabbitErrorCode code,
                    std::string message,
                    bool retryable)
        : message_(std::move(message)), code_(code), retryable_(retryable)
    {
    }

    RabbitException() = delete;

  private:
    std::string message_;
    RabbitErrorCode code_{RabbitErrorCode::kNone};
    bool retryable_{false};
};

using RabbitExceptionCallback = std::function<void(const RabbitException &)>;
}
}
