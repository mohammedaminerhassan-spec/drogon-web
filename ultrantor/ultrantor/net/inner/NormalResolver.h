#pragma once
#include <ultrantor/net/Resolver.h>
#include <ultrantor/utils/NonCopyable.h>
#include <ultrantor/utils/ConcurrentTaskQueue.h>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>
#include <thread>

namespace ultrantor
{
constexpr size_t kResolveBufferLength{16 * 1024};
class NormalResolver : public Resolver,
                       public NonCopyable,
                       public std::enable_shared_from_this<NormalResolver>
{
  public:
    virtual void resolve(const std::string& hostname,
                         const Callback& callback) override;
    virtual void resolve(const std::string& hostname,
                         const ResolverResultsCallback& callback) override;
    explicit NormalResolver(size_t timeout)
        : timeout_(timeout), resolveBuffer_(kResolveBufferLength)
    {
    }
    virtual ~NormalResolver()
    {
    }

  private:
    using CacheMap = std::unordered_map<
        std::string,
        std::pair<std::shared_ptr<std::vector<ultrantor::InetAddress>>,
                  ultrantor::Date>>;
    // Caller must hold globalMutex(). Hard bound mirroring
    // HttpClient's dnsCacheInsert: on a new-host insert into a full
    // cache, purge expired entries first, then evict an arbitrary
    // one. timeoutSeconds==0 keeps the historical never-expire
    // semantics (nothing counts as expired, so eviction falls back
    // to begin()).
    static void insertCacheEntry(CacheMap& cache,
                                 const std::string& hostname,
                                 const std::shared_ptr<
                                     std::vector<ultrantor::InetAddress>>& addrs,
                                 const ultrantor::Date& now,
                                 size_t timeoutSeconds)
    {
        const size_t kMaxEntries = 1024;
        if (cache.size() >= kMaxEntries && cache.count(hostname) == 0)
        {
            for (auto it = cache.begin();
                 it != cache.end() && cache.size() >= kMaxEntries;)
            {
                const bool expired =
                    timeoutSeconds != 0 &&
                    !(it->second.second.after(
                          static_cast<double>(timeoutSeconds)) >
                      now);
                if (expired)
                    it = cache.erase(it);
                else
                    ++it;
            }
            if (cache.size() >= kMaxEntries)
                cache.erase(cache.begin());
        }
        cache[hostname] = std::make_pair(addrs, now);
    }
    static std::unordered_map<
        std::string,
        std::pair<std::shared_ptr<std::vector<ultrantor::InetAddress>>,
                  ultrantor::Date>>&
    globalCache()
    {
        static std::unordered_map<
            std::string,
            std::pair<std::shared_ptr<std::vector<ultrantor::InetAddress>>,
                      ultrantor::Date>>
            dnsCache_;
        return dnsCache_;
    }
    static std::mutex& globalMutex()
    {
        static std::mutex mutex_;
        return mutex_;
    }
    static ultrantor::ConcurrentTaskQueue& concurrentTaskQueue()
    {
        static ultrantor::ConcurrentTaskQueue queue(
            std::thread::hardware_concurrency() < 8
                ? 8
                : std::thread::hardware_concurrency(),
            "Dns Queue");
        return queue;
    }
    const size_t timeout_;
    std::vector<char> resolveBuffer_;
};
}
