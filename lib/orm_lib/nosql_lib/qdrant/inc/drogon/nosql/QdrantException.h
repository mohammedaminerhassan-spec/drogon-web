#pragma once

#include <exception>
#include <functional>
#include <string>
#include <utility>

namespace drogon
{
namespace nosql
{
enum class QdrantErrorCode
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
class QdrantException final : public std::exception
{
  public:
    const char *what() const noexcept override
    {
        return message_.data();
    }

    QdrantErrorCode code() const
    {
        return code_;
    }

    int httpStatusCode() const
    {
        return httpStatus_;
    }

    QdrantException(QdrantErrorCode code,
                 const std::string &message,
                 int httpStatus = 0)
        : message_(message), code_(code), httpStatus_(httpStatus)
    {
    }

    QdrantException(QdrantErrorCode code,
                 std::string &&message,
                 int httpStatus = 0)
        : message_(std::move(message)), code_(code), httpStatus_(httpStatus)
    {
    }

    QdrantException() = delete;

  private:
    std::string message_;
    QdrantErrorCode code_{ QdrantErrorCode::kNone };
    int httpStatus_{0};
};

using QdrantExceptionCallback =
    std::function<void(const QdrantException &)>;
}
}
