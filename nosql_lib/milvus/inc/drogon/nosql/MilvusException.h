#pragma once

#include <exception>
#include <functional>
#include <string>
#include <utility>

namespace drogon
{
namespace nosql
{
enum class MilvusErrorCode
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
class MilvusException final : public std::exception
{
  public:
    const char *what() const noexcept override
    {
        return message_.data();
    }

    MilvusErrorCode code() const
    {
        return code_;
    }

    int httpStatusCode() const
    {
        return httpStatus_;
    }

    MilvusException(MilvusErrorCode code,
                 const std::string &message,
                 int httpStatus = 0)
        : message_(message), code_(code), httpStatus_(httpStatus)
    {
    }

    MilvusException(MilvusErrorCode code,
                 std::string &&message,
                 int httpStatus = 0)
        : message_(std::move(message)), code_(code), httpStatus_(httpStatus)
    {
    }

    MilvusException() = delete;

  private:
    std::string message_;
    MilvusErrorCode code_{ MilvusErrorCode::kNone };
    int httpStatus_{0};
};

using MilvusExceptionCallback =
    std::function<void(const MilvusException &)>;
}
}
