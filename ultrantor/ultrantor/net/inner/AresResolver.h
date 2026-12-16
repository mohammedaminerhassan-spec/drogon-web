#pragma once
#include <ultrantor/net/Resolver.h>
#include <ultrantor/utils/NonCopyable.h>
#include <ultrantor/net/EventLoopThread.h>
#include <map>
#include <memory>
#include <unordered_map>
#include <utility>
#include <string.h>

extern "C"
{
    struct ares_addrinfo;
    struct ares_channeldata;
    struct ares_addrinfo_hints;
    using ares_channel = struct ares_channeldata*;
}
namespace ultrantor
{
class AresResolver : public Resolver,
                     public NonCopyable,
                     public std::enable_shared_from_this<AresResolver>
{
  public:
    AresResolver(ultrantor::EventLoop* loop, size_t timeout);
    ~AresResolver();

    virtual void resolve(const std::string& hostname,
                         const Callback& cb) override
    {
        bool cached = false;
        InetAddress inet;
        {
            std::lock_guard<std::mutex> lock(globalMutex());
            auto iter = globalCache().find(hostname);
            if (iter != globalCache().end())
            {
                auto& cachedAddr = iter->second;
                if (cachedAddr.first && !cachedAddr.first->empty() &&
                    (timeout_ == 0 ||
                     cachedAddr.second.after(timeout_) >
                         ultrantor::Date::date()))
                {
                    inet = (*cachedAddr.first)[0];
                    cached = true;
                }
            }
        }
        if (cached)
        {
            cb(inet);
            return;
        }
        if (loop_->isInLoopThread())
        {
            resolveInLoop(hostname,
                          [cb](const std::vector<ultrantor::InetAddress>& inets) {
                              cb(inets.empty() ? InetAddress{} : inets[0]);
                          });
        }
        else
        {
            loop_->queueInLoop([thisPtr = shared_from_this(), hostname, cb]() {
                thisPtr->resolveInLoop(
                    hostname,
                    [cb](const std::vector<ultrantor::InetAddress>& inets) {
                        cb(inets.empty() ? InetAddress{} : inets[0]);
                    });
            });
        }
    }

    virtual void resolve(const std::string& hostname,
                         const ResolverResultsCallback& cb) override
    {
        std::shared_ptr<std::vector<ultrantor::InetAddress>> inets_ptr{nullptr};
        {
            std::lock_guard<std::mutex> lock(globalMutex());
            auto iter = globalCache().find(hostname);
            if (iter != globalCache().end())
            {
                auto& cachedAddr = iter->second;
                if (cachedAddr.first && !cachedAddr.first->empty() &&
                    (timeout_ == 0 ||
                     cachedAddr.second.after(timeout_) >
                         ultrantor::Date::date()))
                {
                    inets_ptr = cachedAddr.first;
                }
            }
        }
        if (inets_ptr)
        {
            cb(*inets_ptr);
            return;
        }
        if (loop_->isInLoopThread())
        {
            resolveInLoop(hostname, cb);
        }
        else
        {
            loop_->queueInLoop([thisPtr = shared_from_this(), hostname, cb]() {
                thisPtr->resolveInLoop(hostname, cb);
            });
        }
    }

  private:
    struct QueryData
    {
        AresResolver* owner_;
        ResolverResultsCallback callback_;
        std::string hostname_;
        QueryData(AresResolver* o,
                  const ResolverResultsCallback& cb,
                  const std::string& hostname)
            : owner_(o), callback_(cb), hostname_(hostname)
        {
        }
    };
    void resolveInLoop(const std::string& hostname,
                       const ResolverResultsCallback& cb);
    void init();
    ultrantor::EventLoop* loop_;
    std::shared_ptr<bool> loopValid_;
    ares_channel ctx_{nullptr};
    bool timerActive_{false};
    using ChannelList = std::map<int, std::unique_ptr<ultrantor::Channel>>;
    ChannelList channels_;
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
            dnsCache;
        return dnsCache;
    }
    static std::mutex& globalMutex()
    {
        static std::mutex mutex_;
        return mutex_;
    }
    static EventLoop* getLoop()
    {
        static EventLoopThread loopThread;
        loopThread.run();
        return loopThread.getLoop();
    }
    const size_t timeout_{60};

    void onRead(int sockfd);
    void onTimer();
    void onQueryResult(int status,
                       struct ares_addrinfo* result,
                       const std::string& hostname,
                       const ResolverResultsCallback& callback);
    void onSockCreate(int sockfd, int type);
    void onSockStateChange(int sockfd, bool read, bool write);

    static void ares_hostcallback_(void* data,
                                   int status,
                                   int timeouts,
                                   struct ares_addrinfo* hostent);
#ifdef _WIN32
    static int ares_sock_createcallback_(SOCKET sockfd, int type, void* data);
#else
    static int ares_sock_createcallback_(int sockfd, int type, void* data);
#endif
    static void ares_sock_statecallback_(void* data,
#ifdef _WIN32
                                         SOCKET sockfd,
#else
                                         int sockfd,
#endif
                                         int read,
                                         int write);
    struct LibraryInitializer
    {
        LibraryInitializer();
        ~LibraryInitializer();
        ares_addrinfo_hints* hints_;
    };
    static LibraryInitializer libraryInitializer_;
};
}
