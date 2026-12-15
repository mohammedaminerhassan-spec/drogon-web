#pragma once

#include <exception>
#include <functional>
#include <string>
#include <utility>

namespace drogon
{
namespace nosql
{
enum class ElasticsearchErrorCode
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
class ElasticsearchException final : public std::exception
{
  public:
    const char *what() const noexcept override
    {
        return message_.data();
    }

    ElasticsearchErrorCode code() const
    {
        return code_;
    }

    int httpStatusCode() const
    {
        return httpStatus_;
    }

    ElasticsearchException(ElasticsearchErrorCode code,
                 const std::string &message,
                 int httpStatus = 0)
        : message_(message), code_(code), httpStatus_(httpStatus)
    {
    }

    ElasticsearchException(ElasticsearchErrorCode code,
                 std::string &&message,
                 int httpStatus = 0)
        : message_(std::move(message)), code_(code), httpStatus_(httpStatus)
    {
    }

    ElasticsearchException() = delete;

  private:
    std::string message_;
    ElasticsearchErrorCode code_{ ElasticsearchErrorCode::kNone };
    int httpStatus_{0};
};

using ElasticsearchExceptionCallback =
    std::function<void(const ElasticsearchException &)>;
}
}
