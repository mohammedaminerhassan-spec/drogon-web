#pragma once

#include <drogon/orm/DbClient.h>
#include <drogon/orm/DbConfig.h>
#include <drogon/orm/DbRouting.h>
#include <drogon/HttpAppFramework.h>
#include <drogon/IOThreadStorage.h>
#include <trantor/utils/NonCopyable.h>
#include <trantor/net/EventLoop.h>
#include <string>
#include <memory>

namespace drogon
{
namespace orm
{
class DbClientManager : public trantor::NonCopyable
{
  public:
    void createDbClients(const std::vector<trantor::EventLoop *> &ioLoops);

    DbClientPtr getDbClient(const std::string &name)
    {
        assert(dbClientsMap_.find(name) != dbClientsMap_.end());
        return dbClientsMap_[name];
    }

    ~DbClientManager();

    DbClientPtr getFastDbClient(const std::string &name)
    {
        auto iter = dbFastClientsMap_.find(name);
        assert(iter != dbFastClientsMap_.end());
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
