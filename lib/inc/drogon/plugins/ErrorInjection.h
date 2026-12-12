#pragma once

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/drogon_callbacks.h>
#include <drogon/plugins/Plugin.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace drogon
{
namespace plugin
{
class DROGON_EXPORT ErrorInjection : public drogon::Plugin<ErrorInjection>,
                                     public std::enable_shared_from_this<
                                         ErrorInjection>
{
  public:
    struct Rule
    {
        std::string name;
        std::string headerName;
        std::string headerValue;
        std::string pathPrefix;
        int delayMs{0};
        int statusCode{0};
        bool abortConnection{false};
        double probability{1.0};
    };

    ErrorInjection()
    {
    }

    ~ErrorInjection() override = default;

    void initAndStart(const Json::Value &config) override;
    void shutdown() override;
    bool addRule(Rule rule);
    bool removeRule(const std::string &name);
    void clearRules();
    std::vector<Rule> listRules() const;

    std::size_t ruleCount() const;
    void setEnabled(bool enabled);
    bool enabled() const;
    int maxDelayMs() const;
    void setMaxDelayMs(int maxDelayMs);
    std::uint64_t injectedCount() const
    {
        return injectedCount_.load();
    }
    std::uint64_t matchedCount() const
    {
        return matchedCount_.load();
    }

  private:
    void onPreRouting(const HttpRequestPtr &req,
                      AdviceCallback &&callback,
                      AdviceChainCallback &&chain);

    static bool matches(const Rule &rule, const HttpRequestPtr &req);
    static bool isHardcodedExemptPath(const std::string &path);
    bool isExemptPath(const std::string &path) const;
    bool sample(double probability) const;
    bool validateRule(const Rule &rule, std::string &reason) const;

    mutable std::mutex rulesMutex_;
    std::vector<Rule> rules_;
    std::vector<std::string> exemptPaths_;
    std::atomic<bool> enabled_{false};
    std::atomic<int> maxDelayMs_{5000};
    std::atomic<std::uint64_t> matchedCount_{0};
    std::atomic<std::uint64_t> injectedCount_{0};
};
}
}
