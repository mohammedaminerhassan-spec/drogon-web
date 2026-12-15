#pragma once

#include <drogon/exports.h>
#include <drogon/orm/DbClient.h>
#include <ultrantor/utils/NonCopyable.h>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace drogon
{
namespace orm
{
class DROGON_EXPORT DbRouting : public ultrantor::NonCopyable
{
  public:
    using ShardRouter =
        std::function<std::string(std::string_view shardKey,
                                  std::string_view logicalName)>;

    static DbRouting &instance();

    void registerPrimary(const std::string &logicalName, DbClientPtr client);
    void registerReplica(const std::string &logicalName, DbClientPtr client);
    void setShardRouter(ShardRouter router);

    DbClientPtr getPrimaryClient(const std::string &logicalName) const;
    DbClientPtr getReadClient(const std::string &logicalName) const;
    DbClientPtr getShardClient(const std::string &logicalName,
                               std::string_view shardKey) const;
    DbClientPtr readClientFor(const DbClientPtr &primary) const;

    bool hasPrimary(const std::string &logicalName) const;
    bool hasReplica(const std::string &logicalName) const;

    void clear(const std::string &logicalName);
    std::vector<DbClientPtr> drainReplicas(const std::string &logicalName);
    void clearAll();

    static int &readFromPrimaryDepth() noexcept
    {
        thread_local int depth = 0;
        return depth;
    }
    static bool readFromPrimaryActive() noexcept
    {
        return readFromPrimaryDepth() > 0;
    }

    class DROGON_EXPORT ScopedReadFromPrimary
    {
      public:
        ScopedReadFromPrimary() noexcept
        {
            ++DbRouting::readFromPrimaryDepth();
        }
        ~ScopedReadFromPrimary()
        {
            --DbRouting::readFromPrimaryDepth();
        }
        ScopedReadFromPrimary(const ScopedReadFromPrimary &) = delete;
        ScopedReadFromPrimary &operator=(const ScopedReadFromPrimary &) =
            delete;
    };

  private:
    DbRouting() = default;
    DbClientPtr pickReplicaLocked(const std::string &logicalName) const;
    std::shared_ptr<std::atomic<size_t>> counterForLocked(
        const std::string &logicalName);
    mutable std::shared_mutex mutex_;
    std::unordered_map<std::string, DbClientPtr> primaries_;
    std::unordered_map<std::string, std::vector<DbClientPtr>> replicas_;
    // Reverse index so readClientFor(primary) is O(1) instead of a scan.
    std::unordered_map<DbClient *, std::string> primaryNameByClient_;
    mutable std::unordered_map<std::string,
                               std::shared_ptr<std::atomic<size_t>>>
        roundRobin_;
    ShardRouter shardRouter_;
};

}
}
