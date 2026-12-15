#pragma once

#include <drogon/orm/DbClient.h>
#include <drogon/orm/DbConfig.h>
#include <drogon/orm/DbRouting.h>
#include <drogon/HttpAppFramework.h>
#include <drogon/IOThreadStorage.h>
#include <ultrantor/utils/NonCopyable.h>
#include <ultrantor/net/EventLoop.h>
#include <string>
#include <memory>
#include <cstdlib>

namespace drogon
{
namespace orm
{
class DbClientManager : public ultrantor::NonCopyable
{
  public:
    void createDbClients(const std::vector<ultrantor::EventLoop *> &ioLoops);

    DbClientPtr getDbClient(const std::string &name)
    {
        auto iter = dbClientsMap_.find(name);
        if (iter == dbClientsMap_.end())
        {
            LOG_FATAL << "DbClientManager: no db client named '" << name
                      << "'";
            std::abort();
        }
        return iter->second;
    }

    ~DbClientManager();

    DbClientPtr getFastDbClient(const std::string &name)
    {
        auto iter = dbFastClientsMap_.find(name);
        if (iter == dbFastClientsMap_.end())
        {
            LOG_FATAL << "DbClientManager: no fast db client named '" << name
                      << "'";
            std::abort();
        }
        return iter->second.getThreadData();
    }

    bool hasDbClient(const std::string &name) const noexcept
    {
        return dbClientsMap_.find(name) != dbClientsMap_.end();
    }

    bool hasFastDbClient(const std::string &name) const noexcept
    {
        return dbFastClientsMap_.find(name) != dbFastClientsMap_.end();
    }

    void addDbClient(const DbConfig &config);
    bool areAllDbClientsAvailable() const noexcept;
    void registerDbReplica(const std::string &logicalName, DbClientPtr client)
    {
        DbRouting::instance().registerReplica(logicalName,
                                              std::move(client));
    }
    bool hasDbReplica(const std::string &logicalName) const
    {
        return DbRouting::instance().hasReplica(logicalName);
    }
    DbClientPtr getReadDbClient(const std::string &name)
    {
        DbClientPtr readClient = DbRouting::instance().getReadClient(name);
        return readClient ? readClient : getDbClient(name);
    }
    void setDbShardRouter(DbRouting::ShardRouter router)
    {
        DbRouting::instance().setShardRouter(std::move(router));
    }
    DbClientPtr getShardDbClient(const std::string &logicalName,
                                 std::string_view shardKey)
    {
        DbClientPtr shardClient =
            DbRouting::instance().getShardClient(logicalName, shardKey);
        return shardClient ? shardClient : getDbClient(logicalName);
    }

  private:
    std::map<std::string, DbClientPtr> dbClientsMap_;

    struct DbInfo
    {
        std::string connectionInfo_;
        DbConfig config_;
    };

    std::vector<DbInfo> dbInfos_;
    std::map<std::string, IOThreadStorage<orm::DbClientPtr>> dbFastClientsMap_;
};
}
}
