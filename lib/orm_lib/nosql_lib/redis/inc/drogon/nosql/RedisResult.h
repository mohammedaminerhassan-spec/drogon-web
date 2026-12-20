#pragma once

#include <drogon/exports.h>
#include <drogon/nosql/RedisException.h>
#include <cstddef>
#include <vector>
#include <string>
#include <string_view>
#include <memory>
#include <functional>

struct redisReply;

namespace drogon
{
namespace nosql
{
enum class RedisResultType
{
    kInteger = 0,
    kString,
    kArray,
    kStatus,
    kNil,
    kError
};
// Ownership: a RedisResult is a non-owning view of a hiredis redisReply.
// hiredis frees the reply as soon as the callback that received this
// result returns (default auto-free; see RedisConnection.cc), so a
// RedisResult — and every
// string_view obtained from it (asStringView/valueView) and every child
// RedisResult produced by asArray()/arrayElement() — is valid ONLY for the
// duration of the callback that was handed it. Copy out (asString/asInteger)
// anything that must outlive the callback. Do not store RedisResult objects
// or their views beyond the callback.
class DROGON_EXPORT RedisResult
{
  public:
    explicit RedisResult(redisReply *result) : result_(result)
    {
    }

    // Intentionally does NOT free result_: hiredis owns and frees the
    // reply after the callback completes (see the class comment). Freeing
    // here would double-free, and asArray() children alias the parent tree.
    ~RedisResult() = default;
    RedisResultType type() const noexcept;
    std::string asString() const noexcept(false);
    std::string_view asStringView() const noexcept(false);
    std::string_view valueView() const noexcept(false)
    {
        return asStringView();
    }
    std::vector<RedisResult> asArray() const noexcept(false);
    size_t arraySize() const noexcept(false);
    RedisResult arrayElement(size_t index) const noexcept(false);
    long long asInteger() const noexcept(false);
    std::string getStringForDisplaying() const noexcept;
    std::string getStringForDisplayingWithIndent(
        size_t indent = 0) const noexcept;
    bool isNil() const noexcept;
    explicit operator bool() const
    {
        return !isNil();
    }

  private:
    redisReply *result_;
};

using RedisResultCallback = std::function<void(const RedisResult &)>;
using RedisMessageCallback =
    std::function<void(const std::string &channel, const std::string &message)>;
using RedisBatchResultCallback =
    std::function<void(size_t index, const RedisResult &result)>;
using RedisBatchExceptionCallback =
    std::function<void(size_t index, const RedisException &error)>;

}
}
