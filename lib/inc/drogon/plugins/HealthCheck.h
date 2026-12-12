#pragma once

#include <drogon/HttpResponse.h>
#include <drogon/plugins/Plugin.h>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace drogon
{
namespace plugin
{
class DROGON_EXPORT HealthCheck
    : public drogon::Plugin<HealthCheck>,
      public std::enable_shared_from_this<HealthCheck>
{
  public:
    using SyncChecker = std::function<bool(std::string &detail)>;
    using AsyncCompletion = std::function<void(bool ok, std::string detail)>;
    using AsyncChecker = std::function<void(AsyncCompletion)>;

    HealthCheck()
    {
    }

    ~HealthCheck() override
    {
    }

    void initAndStart(const Json::Value &config) override;
    void shutdown() override;
    void addChecker(const std::string &name, AsyncChecker checker);
    void addSyncChecker(const std::string &name, SyncChecker checker);
    bool removeChecker(const std::string &name);
    void clearCheckers();
    std::vector<std::string> checkerNames() const;

    const std::string &livenessPath() const
    {
        return livenessPath_;
    }

    const std::string &readinessPath() const
    {
        return readinessPath_;
    }

    int timeoutMs() const
    {
        return timeoutMs_;
    }

  private:
    struct CheckerEntry
    {
        std::string name;
        AsyncChecker run;
    };
    void upsertChecker(std::string name, AsyncChecker checker);

    static AsyncChecker makeDbChecker(std::string clientName);
    static AsyncChecker makeRedisChecker(std::string clientName);

    void handleReadiness(
        std::function<void(const HttpResponsePtr &)> &&callback);

    mutable std::mutex checkersMutex_;
    std::vector<CheckerEntry> checkers_;
    std::string livenessPath_{"/healthz"};
    std::string readinessPath_{"/readyz"};
    int timeoutMs_{1000};
};
}
}
