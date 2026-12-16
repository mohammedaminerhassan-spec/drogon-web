#pragma once

#include <drogon/HttpClient.h>
#include <drogon/HttpResponse.h>
#include <drogon/JsonValue.h>
#include <drogon/exports.h>
#include <ultrantor/net/EventLoop.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace drogon
{
namespace discovery
{

struct ServiceInstance
{
    std::string id;
    std::string name;
    std::string address;
    int port{0};
    std::vector<std::string> tags;
    bool healthy{false};
};

struct DiscoveryResult
{
    bool ok{false};
    int statusCode{0};
    std::string error;
};

using DiscoveryCallback = std::function<void(const DiscoveryResult &)>;
using InstancesCallback =
    std::function<void(const DiscoveryResult &,
                       const std::vector<ServiceInstance> &)>;
using StringCallback =
    std::function<void(const DiscoveryResult &, const std::string &)>;

struct DROGON_EXPORT WatchSnapshot
{
    bool endpointValid{false};
    std::string pathPrefix;
    std::string token;
    std::string datacenter;
    double timeoutSeconds{5.0};
    double maxWatchWaitSeconds{0.0};
    double watchPollSeconds{0.0};
    double watchPollIntervalSeconds{0.0};
    HttpClientPtr client;
    std::atomic<bool> destroyed{false};
};
using WatchSnapshotPtr = std::shared_ptr<WatchSnapshot>;

class DROGON_EXPORT WatchHandle
{
  public:
    void cancel();
    bool cancelled() const;
    bool active() const;

  private:
    friend class ConsulClient;
    friend class EtcdClient;
    std::atomic<bool> cancelled_{false};
    std::atomic<bool> active_{false};
};
using WatchHandlePtr = std::shared_ptr<WatchHandle>;

using StringListCallback =
    std::function<void(const DiscoveryResult &,
                       const std::vector<std::string> &)>;

struct ConsulConfig
{
    std::string endpoint{"http://127.0.0.1:8500"};
    std::string token;
    std::string datacenter;
    double timeoutSeconds{5.0};
    double maxWatchWaitSeconds{60.0};
};
class DROGON_EXPORT ConsulClient
{
  public:
    struct Registration
    {
        std::string id;
        std::string name;
        std::string address;
        int port{0};
        std::vector<std::string> tags;
    };

    explicit ConsulClient(ConsulConfig config, HttpClientPtr client = {});
    ~ConsulClient();
    void registerService(const Registration &registration,
                         DiscoveryCallback callback);
    void deregisterService(const std::string &serviceId,
                           DiscoveryCallback callback);
    void serviceNames(StringListCallback callback);
    void instances(const std::string &serviceName,
                   bool passingOnly,
                   InstancesCallback callback);
    WatchHandlePtr watchServices(
        const std::string &serviceName,
        bool passingOnly,
        std::function<void(const DiscoveryResult &,
                           const std::vector<ServiceInstance> &,
                           uint64_t consulIndex)> onChange);

  private:
    static void watchStep(const WatchSnapshotPtr &snapshot,
                          const std::string &serviceName,
                          bool passingOnly,
                          uint64_t index,
                          const WatchHandlePtr &handle,
                          const std::function<void(const DiscoveryResult &,
                                                   const std::vector<ServiceInstance> &,
                                                   uint64_t)> &onChange,
                          double backoffSeconds);
    HttpRequestPtr makeRequest(HttpMethod method, const std::string &path);

    ConsulConfig config_;
    HttpClientPtr client_;
    std::string clientHost_;
    std::string pathPrefix_;
    bool endpointValid_{false};
    WatchSnapshotPtr watchSnapshot_;
};

struct EtcdConfig
{
    std::string endpoint{"http://127.0.0.1:2379"};
    std::string token;
    double timeoutSeconds{5.0};
    double watchPollSeconds{30.0};
    double watchPollIntervalSeconds{1.0};
};
class DROGON_EXPORT EtcdClient
{
  public:
    explicit EtcdClient(EtcdConfig config, HttpClientPtr client = {});
    ~EtcdClient();
    void put(const std::string &key,
             const std::string &value,
             DiscoveryCallback callback);
    void get(const std::string &key, StringCallback callback);
    void deleteKey(const std::string &key, DiscoveryCallback callback);
    WatchHandlePtr watchKey(
        const std::string &key,
        std::function<void(const DiscoveryResult &,
                           const std::string &value,
                           int64_t modRevision)> onChange);

  private:
    static void watchStep(const WatchSnapshotPtr &snapshot,
                          const std::string &key,
                          const WatchHandlePtr &handle,
                          int64_t knownRevision,
                          const std::chrono::steady_clock::time_point &deadline,
                          const std::function<void(const DiscoveryResult &,
                                                   const std::string &,
                                                   int64_t)> &onChange,
                          double backoffSeconds);
    void postJson(const std::string &path,
                  const JsonValue &body,
                  const std::function<void(const DiscoveryResult &,
                                           const JsonValue &)> &done);
    static void postJsonSnapshot(const WatchSnapshotPtr &snapshot,
                                 const std::string &path,
                                 const JsonValue &body,
                                 const std::function<void(const DiscoveryResult &,
                                                          const JsonValue &)>
                                     &done);

    EtcdConfig config_;
    HttpClientPtr client_;
    std::string clientHost_;
    std::string pathPrefix_;
    bool endpointValid_{false};
    WatchSnapshotPtr watchSnapshot_;
};
class DROGON_EXPORT ServiceRegistryCache
{
  public:
    void put(const std::string &service,
             std::vector<ServiceInstance> instances,
             std::chrono::milliseconds ttl);
    bool erase(const std::string &service);
    void clear();
    std::optional<std::vector<ServiceInstance>> get(
        const std::string &service,
        bool includeStale = false) const;
    std::shared_ptr<const std::vector<ServiceInstance>> getSnapshot(
        const std::string &service,
        bool includeStale = false) const;
    std::vector<std::string> services() const;
    size_t size() const;
    std::string lastError() const;
    void setLastError(std::string error);

  private:
    struct Entry
    {
        std::shared_ptr<const std::vector<ServiceInstance>> instances;
        std::chrono::steady_clock::time_point expiresAt;
        bool stale{false};
    };
    mutable std::mutex mutex_;
    mutable std::unordered_map<std::string, Entry> entries_;
    std::string lastError_;
};
class DROGON_EXPORT DiscoveryAutoRefresher
    : public std::enable_shared_from_this<DiscoveryAutoRefresher>
{
  public:
    DiscoveryAutoRefresher(
        ConsulClient &client,
        ServiceRegistryCache &cache,
        std::vector<std::string> services,
        std::chrono::milliseconds interval,
        std::chrono::milliseconds ttl);
    ~DiscoveryAutoRefresher();

    void start(ultrantor::EventLoop *loop);
    void stop();
    void refreshOnce();
    bool running() const;

  private:
    void scheduleNext();
    ConsulClient &client_;
    ServiceRegistryCache &cache_;
    std::vector<std::string> services_;
    std::chrono::milliseconds interval_;
    std::chrono::milliseconds ttl_;
    ultrantor::EventLoop *loop_{nullptr};
    uint64_t timerId_{0};
    std::atomic<bool> running_{false};
    std::atomic<bool> refreshInFlight_{false};
};

}
}
