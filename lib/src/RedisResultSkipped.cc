#include "drogon/nosql/RedisResult.h"
#include "ultrantor/utils/Logger.h"

namespace drogon
{
namespace nosql
{
namespace
{
// The noexcept accessors below must not abort; log the missing-backend
// condition once and fall back to empty-result values. The non-noexcept
// accessors (asString/asArray/asInteger) keep the fail-fast abort.
void logRedisUnsupportedOnce()
{
    static const bool logged = [] {
        LOG_ERROR << "Redis is not supported by drogon, please install the "
                     "hiredis library first.";
        return true;
    }();
    (void)logged;
}
}  // namespace

std::string RedisResult::getStringForDisplaying() const noexcept
{
    logRedisUnsupportedOnce();
    return "";
}

std::string RedisResult::getStringForDisplayingWithIndent(
    size_t ) const noexcept
{
    logRedisUnsupportedOnce();
    return "";
}

std::string RedisResult::asString() const noexcept(false)
{
    LOG_FATAL << "Redis is not supported by drogon, please install the "
                 "hiredis library first.";
    abort();
}

RedisResultType RedisResult::type() const noexcept
{
    logRedisUnsupportedOnce();
    return RedisResultType::kNil;
}

std::vector<RedisResult> RedisResult::asArray() const noexcept(false)
{
    LOG_FATAL << "Redis is not supported by drogon, please install the "
                 "hiredis library first.";
    abort();
}

long long RedisResult::asInteger() const noexcept(false)
{
    LOG_FATAL << "Redis is not supported by drogon, please install the "
                 "hiredis library first.";
    abort();
}

bool RedisResult::isNil() const noexcept
{
    logRedisUnsupportedOnce();
    return true;
}
}
}
