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
    const std::vector<std::vector<std::string>> &,
    RedisBatchResultCallback &&,
    RedisBatchExceptionCallback &&)
{
    // Redis support not compiled in; newRedisClient() aborts first.
}
}
}
