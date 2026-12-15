#pragma once

#include <drogon/HttpClient.h>
#include <drogon/plugins/Plugin.h>
#include <drogon/utils/monitoring/Collector.h>
#include <ultrantor/net/EventLoop.h>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace drogon
{
namespace plugin
{
class DROGON_EXPORT Alerting : public drogon::Plugin<Alerting>,
                               public std::enable_shared_from_this<Alerting>
{
  public:
    struct AlertEvent
    {
        std::string ruleName;
        std::string severity{"warning"};
        std::string metric;
        std::string condition;
        double value{0};
        double threshold{0};
        bool firing{true};
        int64_t timestampUnixSeconds{0};
        std::map<std::string, std::string> labels;
    };
    using AlertListener = std::function<void(const AlertEvent &)>;

    Alerting() = default;
    ~Alerting() override;

    void initAndStart(const JsonValue &config) override;
    void shutdown() override;
    void addRuleListener(AlertListener listener);
    void registerCollector(
        const std::shared_ptr<monitoring::CollectorBase> &collector);
    std::shared_ptr<monitoring::CollectorBase> getCollector(
        const std::string &name) const;
    std::vector<std::string> ruleNames() const;

  private:
    enum class RuleState
    {
        Idle,
        Pending,
        Firing,
        Cooldown
    };
    struct Rule
    {
        std::string name;
        std::string metric;
        std::string op;
        double threshold{0};
        double forSeconds{0};
        double cooldownSeconds{0};
        std::string severity{"warning"};
        std::string webhookUrl;
        bool logOnly{false};
        std::map<std::string, std::string> labels;
    };
    struct RuleRuntime
    {
        Rule rule;
        RuleState state{RuleState::Idle};
        std::chrono::steady_clock::time_point since{};
        std::chrono::steady_clock::time_point cooldownUntil{};
        bool missingWarned{false};
    };
    struct SampleView
    {
        std::string name;
        double value{0};
        std::map<std::string, std::string> labels;
    };

    void startTimerOnLoop();
    void evaluate();
    void dispatchEvent(const AlertEvent &event, const Rule &rule);
    void postWebhook(const AlertEvent &event, const std::string &url);
    void scheduleCollectorConfig(const JsonValue &config);

    double intervalSeconds_{10.0};
    double webhookTimeoutSeconds_{5.0};

    mutable std::mutex collectorsMutex_;
    std::unordered_map<std::string,
                       std::shared_ptr<monitoring::CollectorBase>>
        collectors_;

    mutable std::mutex rulesMutex_;
    std::vector<RuleRuntime> rules_;

    mutable std::mutex listenersMutex_;
    std::vector<AlertListener> listeners_;

    ultrantor::TimerId timerId_{ultrantor::InvalidTimerId};
    std::unordered_map<std::string, drogon::HttpClientPtr> webhookClients_;
};
}
}
