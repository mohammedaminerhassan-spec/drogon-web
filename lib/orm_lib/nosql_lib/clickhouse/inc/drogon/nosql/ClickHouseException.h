#pragma once

#include <exception>
#include <functional>
#include <string>
#include <utility>

namespace drogon
{
namespace nosql
{
enum class ClickHouseErrorCode
{
    kNone = 0,
    kUnknown,
    kInvalidArgument,
    kConnection,
    kTimeout,
    kServerError,
    kConversionError,
    kTooManyRows,
    kInternalError,
    kOverloaded
};
class ClickHouseException final : public std::exception
{
  public:
    const char *what() const noexcept override
    {
        return message_.data();
    }

    ClickHouseErrorCode code() const
    {
        return code_;
    }

    int httpStatusCode() const
    {
        return httpStatus_;
    }

    ClickHouseException(ClickHouseErrorCode code,
                        const std::string &message,
                        int httpStatus = 0)
        : message_(message), code_(code), httpStatus_(httpStatus)
    {
    }

    ClickHouseException(ClickHouseErrorCode code,
                        std::string &&message,
                        int httpStatus = 0)
        : message_(std::move(message)), code_(code), httpStatus_(httpStatus)
    {
    }

    ClickHouseException() = delete;

  private:
    std::string message_;
    ClickHouseErrorCode code_{ClickHouseErrorCode::kNone};
    int httpStatus_{0};
};

using ClickHouseExceptionCallback =
    std::function<void(const ClickHouseException &)>;
}
}
