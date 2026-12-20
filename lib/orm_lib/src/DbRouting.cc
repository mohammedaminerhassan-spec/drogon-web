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
    std::unique_lock<std::shared_mutex> lock(mutex_);
    auto existingIt = primaries_.find(logicalName);
    if (existingIt != primaries_.end() && existingIt->second)
    {
        primaryNameByClient_.erase(existingIt->second.get());
    }
    DbClient *raw = client.get();
    primaries_[logicalName] = std::move(client);
    primaryNameByClient_[raw] = logicalName;
    (void)counterForLocked(logicalName);
}

std::shared_ptr<std::atomic<size_t>> DbRouting::counterForLocked(
    const std::string &logicalName)
{
    auto it = roundRobin_.find(logicalName);
    if (it != roundRobin_.end())
    {
        return it->second;
    }
    auto counter = std::make_shared<std::atomic<size_t>>(0);
    roundRobin_.emplace(logicalName, counter);
    return counter;
}

void DbRouting::registerReplica(const std::string &logicalName,
                                DbClientPtr client)
{
    if (!client)
    {
        return;
    }
    std::unique_lock<std::shared_mutex> lock(mutex_);
    (void)counterForLocked(logicalName);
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
    std::unique_lock<std::shared_mutex> lock(mutex_);
    shardRouter_ = std::move(router);
}

DbClientPtr DbRouting::pickReplicaLocked(
    const std::string &logicalName) const
{
    std::shared_lock<std::shared_mutex> lock(mutex_);
    auto it = replicas_.find(logicalName);
    if (it == replicas_.end() || it->second.empty())
    {
        return nullptr;
    }
    auto counterIt = roundRobin_.find(logicalName);
    if (counterIt == roundRobin_.end())
    {
        return it->second.front();
    }
    const size_t index =
        counterIt->second->fetch_add(1, std::memory_order_relaxed) %
        it->second.size();
    return it->second[index];
}

DbClientPtr DbRouting::getPrimaryClient(const std::string &logicalName) const
{
    std::shared_lock<std::shared_mutex> lock(mutex_);
    auto it = primaries_.find(logicalName);
    return it == primaries_.end() ? nullptr : it->second;
}

DbClientPtr DbRouting::getReadClient(const std::string &logicalName) const
{
    if (readFromPrimaryActive())
    {
        return getPrimaryClient(logicalName);
    }
    DbClientPtr replica = pickReplicaLocked(logicalName);
    return replica ? replica : getPrimaryClient(logicalName);
}

DbClientPtr DbRouting::getShardClient(const std::string &logicalName,
                                      std::string_view shardKey) const
{
    ShardRouter router;
    {
        std::shared_lock<std::shared_mutex> lock(mutex_);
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
    std::shared_lock<std::shared_mutex> lock(mutex_);
    auto nameIt = primaryNameByClient_.find(primary.get());
    if (nameIt == primaryNameByClient_.end())
    {
        return primary;
    }
    auto replicaIt = replicas_.find(nameIt->second);
    if (replicaIt == replicas_.end() || replicaIt->second.empty())
    {
        return primary;
    }
    auto counterIt = roundRobin_.find(nameIt->second);
    if (counterIt == roundRobin_.end())
    {
        return replicaIt->second.front();
    }
    const size_t index =
        counterIt->second->fetch_add(1, std::memory_order_relaxed) %
        replicaIt->second.size();
    return replicaIt->second[index];
}

bool DbRouting::hasPrimary(const std::string &logicalName) const
{
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return primaries_.find(logicalName) != primaries_.end();
}

bool DbRouting::hasReplica(const std::string &logicalName) const
{
    std::shared_lock<std::shared_mutex> lock(mutex_);
    auto it = replicas_.find(logicalName);
    return it != replicas_.end() && !it->second.empty();
}

void DbRouting::clear(const std::string &logicalName)
{
    std::unique_lock<std::shared_mutex> lock(mutex_);
    primaries_.erase(logicalName);
    replicas_.erase(logicalName);
    roundRobin_.erase(logicalName);
    for (auto it = primaryNameByClient_.begin();
         it != primaryNameByClient_.end();)
    {
        if (it->second == logicalName)
        {
            it = primaryNameByClient_.erase(it);
        }
        else
        {
            ++it;
        }
    }
}

std::vector<DbClientPtr> DbRouting::drainReplicas(
    const std::string &logicalName)
{
    std::unique_lock<std::shared_mutex> lock(mutex_);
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
    std::unique_lock<std::shared_mutex> lock(mutex_);
    primaries_.clear();
    replicas_.clear();
    roundRobin_.clear();
    primaryNameByClient_.clear();
    shardRouter_ = nullptr;
}

}
}
