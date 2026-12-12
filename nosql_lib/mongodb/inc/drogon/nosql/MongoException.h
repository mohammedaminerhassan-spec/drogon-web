#pragma once

#include <exception>
#include <functional>
#include <string>
#include <utility>

namespace drogon
{
namespace nosql
{
enum class MongoErrorCode
{
    kNone = 0,
    kUnknown,
    kInvalidArgument,
    kConnection,
    kServerError,
    kCursorError,
    kConversionError,
    kInternalError
};

// Mirrors RedisException: a final std::exception carrying an enum code
// plus a formatted message. libmongoc domain/code numbers, when
// available, are folded into the message text by the implementation.
class MongoException final : public std::exception
{
  public:
    const char *what() const noexcept override
    {
        return message_.data();
    }

    MongoErrorCode code() const
    {
        return code_;
    }

    MongoException(MongoErrorCode code, const std::string &message)
        : message_(message), code_(code)
    {
    }

    MongoException(MongoErrorCode code, std::string &&message)
        : message_(std::move(message)), code_(code)
    {
    }

    MongoException() = delete;

  private:
    std::string message_;
    MongoErrorCode code_{MongoErrorCode::kNone};
};

using MongoExceptionCallback = std::function<void(const MongoException &)>;
}  // namespace nosql
}  // namespace drogon
