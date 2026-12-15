#include "RedisClientManager.h"
#include <drogon/config.h>
#include <drogon/utils/Utilities.h>
#include <algorithm>
#include <cstdlib>

using namespace drogon::nosql;
using namespace drogon;

void RedisClientManager::createRedisClients(
    const std::vector<ultrantor::EventLoop *> & )
{
    return;
}

void RedisClientManager::createRedisClient(const std::string & ,
                                           const std::string & ,
                                           unsigned short ,
                                           const std::string & ,
                                           const std::string & ,
                                           size_t ,
                                           bool ,
                                           double ,
                                           unsigned int )
{
    LOG_FATAL << "Redis is not supported by drogon, please install the "
                 "hiredis library first.";
    abort();
}
RedisClientManager::~RedisClientManager()
{
}
