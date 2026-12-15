#pragma once

#include <drogon/nosql/RedisClient.h>
#include <drogon/HttpAppFramework.h>
#include <drogon/IOThreadStorage.h>
#include <ultrantor/utils/NonCopyable.h>
#include <ultrantor/net/EventLoop.h>
#include <string>
#include <memory>
#include <cstdlib>

namespace drogon
{
namespace nosql
{
class RedisClientManager : public ultrantor::NonCopyable
{
  public:
    void createRedisClients(const std::vector<ultrantor::EventLoop *> &ioLoops);

    RedisClientPtr getRedisClient(const std::string &name)
    {
        auto iter = redisClientsMap_.find(name);
        if (iter == redisClientsMap_.end())
        {
            LOG_FATAL << "RedisClientManager: no redis client named '" << name
                      << "'";
            std::abort();
        }
        return iter->second;
    }

    RedisClientPtr getFastRedisClient(const std::string &name)
    {
        auto iter = redisFastClientsMap_.find(name);
        if (iter == redisFastClientsMap_.end())
        {
            LOG_FATAL << "RedisClientManager: no fast redis client named '"
                      << name << "'";
            std::abort();
        }
        return iter->second.getThreadData();
    }
    bool hasRedisClient(const std::string &name) const noexcept
    {
        return redisClientsMap_.find(name) != redisClientsMap_.end();
    }

    void createRedisClient(const std::string &name,
                           const std::string &host,
                           unsigned short port,
                           const std::string &username,
                           const std::string &password,
                           size_t connectionNum,
                           bool isFast,
                           double timeout,
                           unsigned int db);
    ~RedisClientManager();

  private:
    std::map<std::string, RedisClientPtr> redisClientsMap_;
    std::map<std::string, IOThreadStorage<RedisClientPtr>> redisFastClientsMap_;

    struct RedisInfo
    {
        std::string name_;
        std::string addr_;
        std::string username_;
        std::string password_;
        unsigned short port_;
        bool isFast_;
        size_t connectionNumber_;
        double timeout_;
        unsigned int db_;
    };

    std::vector<RedisInfo> redisInfos_;
};
}
}
