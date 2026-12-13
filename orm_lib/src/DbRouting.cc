#include <drogon/orm/DbRouting.h>

#include <utility>

namespace drogon
{
namespace orm
{

DbRouting &DbRouting::instance()
{
    static DbRouting routing;
    return routing;
}

void DbRouting::registerPrimary(const std::string &logicalName,
                                DbClientPtr client)
{
    if (!client)
    {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    primaries_[logicalName] = std::move(client);
}

void DbRouting::registerReplica(const std::string &logicalName,
                                DbClientPtr client)
{
    if (!client)
    {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    auto &replicas = replicas_[logicalName];
    for (const auto &existing : replicas)
    {
        if (existing == client)
        {
            return;
        }
    }
    replicas.push_back(std::move(client));
}

void DbRouting::setShardRouter(ShardRouter router)
{
    std::lock_guard<std::mutex> lock(mutex_);
    shardRouter_ = std::move(router);
}

DbClientPtr DbRouting::pickReplicaLocked(
    const std::string &logicalName) const
{
    auto it = replicas_.find(logicalName);
    if (it == replicas_.end() || it->second.empty())
    {
        return nullptr;
    }
    size_t &counter = roundRobin_[logicalName];
    DbClientPtr picked = it->second[counter % it->second.size()];
    ++counter;
    return picked;
}

DbClientPtr DbRouting::getPrimaryClient(const std::string &logicalName) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = primaries_.find(logicalName);
    return it == primaries_.end() ? nullptr : it->second;
}

DbClientPtr DbRouting::getReadClient(const std::string &logicalName) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = primaries_.find(logicalName);
    DbClientPtr primary = it == primaries_.end() ? nullptr : it->second;
    if (readFromPrimaryActive())
    {
        return primary;
    }
    DbClientPtr replica = pickReplicaLocked(logicalName);
    return replica ? replica : primary;
}

DbClientPtr DbRouting::getShardClient(const std::string &logicalName,
                                      std::string_view shardKey) const
{
    ShardRouter router;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        router = shardRouter_;
    }
    if (router)
    {
        const std::string shardName = router(shardKey, logicalName);
        if (!shardName.empty())
        {
            DbClientPtr shard = getPrimaryClient(shardName);
            if (shard)
            {
                return shard;
            }
        }
    }
    return getPrimaryClient(logicalName);
}

DbClientPtr DbRouting::readClientFor(const DbClientPtr &primary) const
{
    if (!primary || readFromPrimaryActive())
    {
        return primary;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto &entry : primaries_)
    {
        if (entry.second == primary)
        {
            DbClientPtr replica = pickReplicaLocked(entry.first);
            return replica ? replica : primary;
        }
    }
    return primary;
}

bool DbRouting::hasPrimary(const std::string &logicalName) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return primaries_.find(logicalName) != primaries_.end();
}

bool DbRouting::hasReplica(const std::string &logicalName) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = replicas_.find(logicalName);
    return it != replicas_.end() && !it->second.empty();
}

void DbRouting::clear(const std::string &logicalName)
{
    std::lock_guard<std::mutex> lock(mutex_);
    primaries_.erase(logicalName);
    replicas_.erase(logicalName);
    roundRobin_.erase(logicalName);
}

std::vector<DbClientPtr> DbRouting::drainReplicas(
    const std::string &logicalName)
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = replicas_.find(logicalName);
    if (it == replicas_.end())
    {
        return {};
    }
    std::vector<DbClientPtr> drained = std::move(it->second);
    replicas_.erase(it);
    roundRobin_.erase(logicalName);
    return drained;
}

void DbRouting::clearAll()
{
    std::lock_guard<std::mutex> lock(mutex_);
    primaries_.clear();
    replicas_.clear();
    roundRobin_.clear();
    shardRouter_ = nullptr;
}

}
}
