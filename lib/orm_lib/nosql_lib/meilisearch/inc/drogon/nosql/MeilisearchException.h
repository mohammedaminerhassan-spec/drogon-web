#pragma once

#include <exception>
#include <functional>
#include <string>
#include <utility>

namespace drogon
{
namespace nosql
{
enum class MeilisearchErrorCode
{
    kNone = 0,
    kUnknown,
    kInvalidArgument,
    kConnection,
    kTimeout,
    kServerError,
    kConversionError,
    kInternalError,
    kOverloaded
};
class MeilisearchException final : public std::exception
{
  public:
    const char *what() const noexcept override
    {
        return message_.data();
    }

    MeilisearchErrorCode code() const
    {
        return code_;
    }

    int httpStatusCode() const
    {
        return httpStatus_;
    }

    MeilisearchException(MeilisearchErrorCode code,
                 const std::string &message,
                 int httpStatus = 0)
        : message_(message), code_(code), httpStatus_(httpStatus)
    {
    }

    MeilisearchException(MeilisearchErrorCode code,
                 std::string &&message,
                 int httpStatus = 0)
        : message_(std::move(message)), code_(code), httpStatus_(httpStatus)
    {
    }

    MeilisearchException() = delete;

  private:
    std::string message_;
    MeilisearchErrorCode code_{ MeilisearchErrorCode::kNone };
    int httpStatus_{0};
};

using MeilisearchExceptionCallback =
    std::function<void(const MeilisearchException &)>;
}
}
