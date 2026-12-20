#include "drogon/nosql/RedisClient.h"

namespace drogon
{
namespace nosql
{
std::shared_ptr<RedisClient> RedisClient::newRedisClient(
    const ultrantor::InetAddress & ,
    size_t ,
    const std::string & ,
    const unsigned int ,
    const std::string & )
{
    LOG_FATAL << "Redis is not supported by drogon, please install the "
                 "hiredis library first.";
    abort();
}

void RedisClient::execCommandsBatch(
    const std::vector<std::vector<std::string>> &commands,
    RedisBatchResultCallback &&,
    RedisBatchExceptionCallback &&exceptionCallback)
{
    // Never leave the caller hanging: the real implementation always invokes
    // one of the callbacks, so a silent no-op here would deadlock async
    // callers waiting on the batch. Mirror the "dispatch rejected" pattern
    // of execCommandsBatchWithDeadline() and report the unsupported-build
    // error through the exception callback for every command index.
    LOG_ERROR << "Redis is not supported by drogon, please install the "
                 "hiredis library first.";
    if (exceptionCallback)
    {
        const RedisException unsupported(
            RedisErrorCode::kInternalError,
            "Redis is not supported by drogon, please install the hiredis "
            "library first.");
        for (size_t i = 0; i < commands.size(); ++i)
        {
            exceptionCallback(i, unsupported);
        }
    }
    else
    {
        LOG_FATAL << "RedisClient::execCommandsBatch called without an "
                     "exception callback in a no-Redis build";
        abort();
    }
}
}
}
