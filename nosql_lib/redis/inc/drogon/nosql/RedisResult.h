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
class DROGON_EXPORT RedisResult
{
  public:
    explicit RedisResult(redisReply *result) : result_(result)
    {
    }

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
// Per-index callbacks for RedisClient::execCommandsBatch. The index is the
// command position in the submitted batch (0-based), delivered in
// submission order on every supported execution path.
using RedisBatchResultCallback =
    std::function<void(size_t index, const RedisResult &result)>;
using RedisBatchExceptionCallback =
    std::function<void(size_t index, const RedisException &error)>;

}
}
