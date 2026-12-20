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
// Blocking getaddrinfo(3) resolver. NOTE: unlike AresResolver (which delivers
// results on its event-loop thread), the callbacks here run on background
// "Dns Queue" worker threads; user callbacks must be thread-safe and must not
// touch loop-affine state directly.
class NormalResolver : public Resolver,
                       public NonCopyable,
                       public std::enable_shared_from_this<NormalResolver>
{
  public:
    virtual void resolve(const std::string& hostname,
                         const Callback& callback) override;
    virtual void resolve(const std::string& hostname,
                         const ResolverResultsCallback& callback) override;
    explicit NormalResolver(size_t timeout) : timeout_(timeout)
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
};
}
