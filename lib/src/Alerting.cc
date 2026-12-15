#include <drogon/HttpAppFramework.h>
#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/plugins/Alerting.h>
#include <drogon/plugins/PromExporter.h>
#include <drogon/utils/monitoring/Counter.h>
#include <drogon/utils/monitoring/Gauge.h>
#include <drogon/utils/monitoring/Histogram.h>
#include <ultrantor/utils/Date.h>
#include <algorithm>
#include <utility>

using namespace drogon;
using namespace drogon::plugin;

namespace
{
double readDouble(const JsonValue &config,
                  const char *key,
                  double fallback,
                  double minValue,
                  double maxValue)
{
    if (!config.isMember(key))
        return fallback;
    const auto &v = config[key];
    if (!v.isNumeric())
    {
        LOG_ERROR << "Alerting: config '" << key
                  << "' must be a number; using default " << fallback;
        return fallback;
    }
    const double value = v.asDouble();
    if (!(value >= minValue && value <= maxValue))
    {
        LOG_ERROR << "Alerting: config '" << key << "'=" << value
                  << " out of range; using default " << fallback;
        return fallback;
    }
    return value;
}

bool compareOp(const std::string &op, double value, double threshold)
{
    if (op == ">")
        return value > threshold;
    if (op == ">=")
        return value >= threshold;
    if (op == "<")
        return value < threshold;
    if (op == "<=")
        return value <= threshold;
    if (op == "==")
        return value == threshold;
    return false;
}

bool isValidOp(const std::string &op)
{
    return op == ">" || op == ">=" || op == "<" || op == "<=" || op == "==";
}
double readDurationField(const JsonValue &rule,
                         const char *snakeKey,
                         const char *camelKey)
{
    const JsonValue *v = nullptr;
    if (rule.isMember(snakeKey))
        v = &rule[snakeKey];
    else if (rule.isMember(camelKey))
        v = &rule[camelKey];
    if (v == nullptr)
        return 0;
    if (!v->isNumeric())
    {
        LOG_ERROR << "Alerting: duration field must be a number; using 0";
        return 0;
    }
    const double value = v->asDouble();
    return value < 0 ? 0 : value;
}

bool labelsMatch(const std::map<std::string, std::string> &sampleLabels,
                 const std::map<std::string, std::string> &required)
{
    for (const auto &kv : required)
    {
        const auto iter = sampleLabels.find(kv.first);
        if (iter == sampleLabels.end() || iter->second != kv.second)
            return false;
    }
    return true;
}
bool splitWebhookUrl(const std::string &url,
                     std::string &base,
                     std::string &path,
                     std::vector<std::pair<std::string, std::string>> &query)
{
    const size_t schemeEnd = url.find("://");
    if (schemeEnd == std::string::npos || schemeEnd == 0)
        return false;
    const size_t authorityStart = schemeEnd + 3;
    const size_t pathStart = url.find('/', authorityStart);
    if (pathStart == std::string::npos)
    {
        base = url;
        path = "/";
        return true;
    }
    base = url.substr(0, pathStart);
    std::string rest = url.substr(pathStart);
    const size_t frag = rest.find('#');
    if (frag != std::string::npos)
        rest.resize(frag);
    const size_t q = rest.find('?');
    if (q == std::string::npos)
    {
        path = rest;
    }
    else
    {
        path = rest.substr(0, q);
        const std::string qs = rest.substr(q + 1);
        size_t start = 0;
        while (start <= qs.size())
        {
            const size_t amp = qs.find('&', start);
            const std::string pair =
                qs.substr(start, amp == std::string::npos
                                     ? std::string::npos
                                     : amp - start);
            if (!pair.empty())
            {
                const size_t eq = pair.find('=');
                if (eq == std::string::npos)
                    query.emplace_back(pair, "");
                else
                    query.emplace_back(pair.substr(0, eq),
                                       pair.substr(eq + 1));
            }
            if (amp == std::string::npos)
                break;
            start = amp + 1;
        }
    }
    if (path.empty())
        path = "/";
    return !base.empty();
}
}

Alerting::~Alerting()
{
    shutdown();
}

void Alerting::shutdown()
{
    if (timerId_ != ultrantor::InvalidTimerId)
    {
        app().getLoop()->invalidateTimer(timerId_);
        timerId_ = ultrantor::InvalidTimerId;
    }
    LOG_TRACE << "Alerting plugin is shutdown!";
}

void Alerting::initAndStart(const JsonValue &config)
{
    intervalSeconds_ = readDouble(config, "interval_seconds", 10.0, 0.1, 3600.0);
    webhookTimeoutSeconds_ =
        readDouble(config, "webhook_timeout_seconds", 5.0, 0.01, 60.0);
    scheduleCollectorConfig(config);

    if (config.isMember("rules"))
    {
        const auto &rules = config["rules"];
        if (!rules.isArray())
        {
            LOG_ERROR << "Alerting: rules must be an array!";
        }
        else
        {
            for (const auto &item : rules)
            {
                if (!item.isObject())
                {
                    LOG_ERROR << "Alerting: rule must be an object; skipped";
                    continue;
                }
                Rule rule;
                rule.name = item.get("name", "").asString();
                rule.metric = item.get("metric", "").asString();
                std::string op;
                double threshold = 0;
                bool haveThreshold = false;
                if (item.isMember("condition") &&
                    item["condition"].isObject())
                {
                    const auto &cond = item["condition"];
                    op = cond.get("op", "").asString();
                    if (cond.isMember("value") && cond["value"].isNumeric())
                    {
                        threshold = cond["value"].asDouble();
                        haveThreshold = true;
                    }
                }
                if (op.empty() && item.isMember("op") && item["op"].isString())
                    op = item["op"].asString();
                if (!haveThreshold && item.isMember("threshold") &&
                    item["threshold"].isNumeric())
                {
                    threshold = item["threshold"].asDouble();
                    haveThreshold = true;
                }
                if (!haveThreshold && item.isMember("value") &&
                    item["value"].isNumeric())
                {
                    threshold = item["value"].asDouble();
                    haveThreshold = true;
                }
                if (rule.name.empty() || rule.metric.empty() ||
                    !isValidOp(op) || !haveThreshold)
                {
                    LOG_ERROR << "Alerting: invalid rule (name/metric/op/"
                                 "threshold missing or invalid); skipped";
                    continue;
                }
                rule.op = std::move(op);
                rule.threshold = threshold;
                rule.forSeconds =
                    readDurationField(item, "for_seconds", "forSeconds");
                rule.cooldownSeconds = readDurationField(
                    item, "cooldown_seconds", "cooldownSeconds");
                if (item.isMember("severity") && item["severity"].isString())
                    rule.severity = item["severity"].asString();
                if (item.isMember("webhook_url") &&
                    item["webhook_url"].isString())
                    rule.webhookUrl = item["webhook_url"].asString();
                if (item.isMember("log_only") && item["log_only"].isBool())
                    rule.logOnly = item["log_only"].asBool();
                if (item.isMember("labels") && item["labels"].isObject())
                {
                    for (const auto &key : item["labels"].getMemberNames())
                    {
                        const auto &v = item["labels"][key];
                        if (v.isString())
                            rule.labels[key] = v.asString();
                        else
                            LOG_ERROR << "Alerting: rule '" << rule.name
                                      << "' label '" << key
                                      << "' must be a string; ignored";
                    }
                }
                RuleRuntime runtime;
                runtime.rule = std::move(rule);
                rules_.push_back(std::move(runtime));
            }
        }
    }

    std::weak_ptr<Alerting> weakPtr = shared_from_this();
    app().getLoop()->queueInLoop([weakPtr]() {
        if (auto self = weakPtr.lock())
            self->startTimerOnLoop();
    });
    LOG_TRACE << "Alerting: interval=" << intervalSeconds_
              << " rules=" << rules_.size();
}

void Alerting::startTimerOnLoop()
{
    if (timerId_ != ultrantor::InvalidTimerId)
        return;
    std::weak_ptr<Alerting> weakPtr = shared_from_this();
    timerId_ = app().getLoop()->runEvery(
        intervalSeconds_, [weakPtr]() {
            if (auto self = weakPtr.lock())
                self->evaluate();
        });
}

void Alerting::scheduleCollectorConfig(const JsonValue &config)
{
    if (!config.isMember("collectors"))
        return;
    const auto &collectors = config["collectors"];
    if (!collectors.isArray())
    {
        LOG_ERROR << "Alerting: collectors must be an array!";
        return;
    }
    for (const auto &collector : collectors)
    {
        if (!collector.isObject())
        {
            LOG_ERROR << "Alerting: collector must be an object!";
            continue;
        }
        const auto name = collector.get("name", "").asString();
        const auto type = collector.get("type", "").asString();
        const auto help = collector.get("help", "").asString();
        std::vector<std::string> labelNames;
        if (collector.isMember("labels"))
        {
            if (!collector["labels"].isArray())
            {
                LOG_ERROR << "Alerting: labels must be an array!";
                continue;
            }
            for (const auto &label : collector["labels"])
            {
                if (label.isString())
                    labelNames.push_back(label.asString());
                else
                    LOG_ERROR << "Alerting: label name must be a string!";
            }
        }
        if (name.empty())
        {
            LOG_ERROR << "Alerting: collector name must not be empty!";
            continue;
        }
        std::shared_ptr<monitoring::CollectorBase> created;
        if (type == "counter")
            created = std::make_shared<monitoring::Collector<monitoring::Counter>>(
                name, help, labelNames);
        else if (type == "gauge")
            created = std::make_shared<monitoring::Collector<monitoring::Gauge>>(
                name, help, labelNames);
        else if (type == "histogram")
            created =
                std::make_shared<monitoring::Collector<monitoring::Histogram>>(
                    name, help, labelNames);
        else
        {
            LOG_ERROR << "Alerting: unknown collector type: " << type;
            continue;
        }
        try
        {
            registerCollector(created);
        }
        catch (const std::exception &e)
        {
            LOG_ERROR << "Alerting: " << e.what();
        }
    }
}

void Alerting::registerCollector(
    const std::shared_ptr<monitoring::CollectorBase> &collector)
{
    std::lock_guard<std::mutex> guard(collectorsMutex_);
    if (collectors_.find(collector->name()) != collectors_.end())
    {
        throw std::runtime_error("The collector named " + collector->name() +
                                 " has been registered!");
    }
    collectors_.insert(std::make_pair(collector->name(), collector));
}

std::shared_ptr<monitoring::CollectorBase> Alerting::getCollector(
    const std::string &name) const
{
    std::lock_guard<std::mutex> guard(collectorsMutex_);
    const auto iter = collectors_.find(name);
    if (iter != collectors_.end())
        return iter->second;
    throw std::runtime_error("Can't find the collector named " + name);
}

void Alerting::addRuleListener(AlertListener listener)
{
    if (!listener)
    {
        LOG_ERROR << "Alerting: ignoring empty rule listener";
        return;
    }
    std::lock_guard<std::mutex> guard(listenersMutex_);
    listeners_.push_back(std::move(listener));
}

std::vector<std::string> Alerting::ruleNames() const
{
    std::lock_guard<std::mutex> guard(rulesMutex_);
    std::vector<std::string> names;
    names.reserve(rules_.size());
    for (const auto &runtime : rules_)
        names.push_back(runtime.rule.name);
    return names;
}

void Alerting::evaluate()
{
    std::vector<std::shared_ptr<monitoring::CollectorBase>> collectors;
    {
        std::lock_guard<std::mutex> guard(collectorsMutex_);
        collectors.reserve(collectors_.size());
        for (const auto &kv : collectors_)
            collectors.push_back(kv.second);
    }
    if (collectors.empty())
    {
        if (auto *prom = app().getPlugin<PromExporter>())
            collectors = prom->collectors();
    }
    std::vector<SampleView> views;
    for (const auto &collector : collectors)
    {
        for (const auto &group : collector->collect())
        {
            for (const auto &sample : group.samples)
            {
                SampleView view;
                view.name = sample.name;
                view.value = sample.value;
                if (group.metric)
                {
                    for (const auto &label : group.metric->labels())
                        view.labels[label.first] = label.second;
                }
                for (const auto &label : sample.exLabels)
                    view.labels[label.first] = label.second;
                views.push_back(std::move(view));
            }
        }
    }

    struct PendingDispatch
    {
        AlertEvent event;
        Rule rule;
    };
    std::vector<PendingDispatch> dispatches;
    {
        std::lock_guard<std::mutex> guard(rulesMutex_);
        const auto now = std::chrono::steady_clock::now();
        const int64_t nowUnix =
            ultrantor::Date::now().microSecondsSinceEpoch() / 1000000;
        for (auto &runtime : rules_)
        {
            const Rule &rule = runtime.rule;
            const SampleView *breach = nullptr;
            bool anyMatch = false;
            for (const auto &view : views)
            {
                if (view.name != rule.metric)
                    continue;
                if (!labelsMatch(view.labels, rule.labels))
                    continue;
                anyMatch = true;
                if (compareOp(rule.op, view.value, rule.threshold))
                {
                    breach = &view;
                    break;
                }
            }
            if (!anyMatch && !runtime.missingWarned)
            {
                LOG_WARN << "Alerting: rule '" << rule.name
                         << "' metric '" << rule.metric
                         << "' has no matching sample";
                runtime.missingWarned = true;
            }
            else if (anyMatch)
            {
                runtime.missingWarned = false;
            }
            const bool breaching = breach != nullptr;
            auto makeEvent = [&](bool firing) {
                AlertEvent event;
                event.ruleName = rule.name;
                event.severity = rule.severity;
                event.metric = rule.metric;
                event.condition = rule.op;
                event.value = breach ? breach->value : 0;
                event.threshold = rule.threshold;
                event.firing = firing;
                event.timestampUnixSeconds = nowUnix;
                if (breach)
                    event.labels = breach->labels;
                return event;
            };
            switch (runtime.state)
            {
                case RuleState::Idle:
                    if (breaching)
                    {
                        if (rule.forSeconds <= 0)
                        {
                            runtime.state = RuleState::Firing;
                            dispatches.push_back(
                                {makeEvent(true), rule});
                        }
                        else
                        {
                            runtime.state = RuleState::Pending;
                            runtime.since = now;
                        }
                    }
                    break;
                case RuleState::Pending:
                    if (!breaching)
                    {
                        runtime.state = RuleState::Idle;
                    }
                    else if (std::chrono::duration<double>(now -
                                                           runtime.since)
                                 .count() >= rule.forSeconds)
                    {
                        runtime.state = RuleState::Firing;
                        dispatches.push_back({makeEvent(true), rule});
                    }
                    break;
                case RuleState::Firing:
                    if (!breaching)
                    {
                        dispatches.push_back({makeEvent(false), rule});
                        if (rule.cooldownSeconds > 0)
                        {
                            runtime.state = RuleState::Cooldown;
                            runtime.cooldownUntil =
                                now + std::chrono::duration_cast<
                                          std::chrono::steady_clock::duration>(
                                          std::chrono::duration<double>(
                                              rule.cooldownSeconds));
                        }
                        else
                        {
                            runtime.state = RuleState::Idle;
                        }
                    }
                    break;
                case RuleState::Cooldown:
                    if (now >= runtime.cooldownUntil)
                        runtime.state = RuleState::Idle;
                    break;
            }
        }
    }
    for (const auto &dispatch : dispatches)
        dispatchEvent(dispatch.event, dispatch.rule);
}

void Alerting::dispatchEvent(const AlertEvent &event, const Rule &rule)
{
    if (event.firing)
    {
        LOG_ERROR << "Alerting: rule '" << event.ruleName << "' firing ("
                  << "severity=" << event.severity
                  << ", metric=" << event.metric << "=" << event.value
                  << ", condition=" << event.condition << " "
                  << event.threshold << ")";
    }
    else
    {
        LOG_INFO << "Alerting: rule '" << event.ruleName << "' resolved";
    }
    std::vector<AlertListener> listeners;
    {
        std::lock_guard<std::mutex> guard(listenersMutex_);
        listeners = listeners_;
    }
    for (const auto &listener : listeners)
    {
        try
        {
            listener(event);
        }
        catch (const std::exception &e)
        {
            LOG_ERROR << "Alerting: rule listener threw for '"
                      << event.ruleName << "': " << e.what();
        }
        catch (...)
        {
            LOG_ERROR << "Alerting: rule listener threw an unknown "
                         "exception for '"
                      << event.ruleName << "'";
        }
    }
    if (event.firing && !rule.logOnly && !rule.webhookUrl.empty())
        postWebhook(event, rule.webhookUrl);
}

void Alerting::postWebhook(const AlertEvent &event, const std::string &url)
{
    std::string base;
    std::string path;
    std::vector<std::pair<std::string, std::string>> query;
    if (!splitWebhookUrl(url, base, path, query))
    {
        LOG_ERROR << "Alerting: invalid webhook_url for rule '"
                  << event.ruleName << "'; notification skipped";
        return;
    }
    auto iter = webhookClients_.find(url);
    if (iter == webhookClients_.end())
    {
        auto client = HttpClient::newHttpClient(url, app().getLoop(), true);
        iter = webhookClients_.emplace(url, std::move(client)).first;
    }
    JsonValue payload(JsonValue::Type::Object);
    payload["alertname"] = event.ruleName;
    payload["rule"] = event.ruleName;
    payload["severity"] = event.severity;
    payload["status"] = "firing";
    payload["metric"] = event.metric;
    payload["value"] = event.value;
    payload["threshold"] = event.threshold;
    payload["condition"] = event.condition;
    JsonValue labels(JsonValue::Type::Object);
    for (const auto &kv : event.labels)
        labels[kv.first] = kv.second;
    payload["labels"] = std::move(labels);
    payload["fired_at_unix"] = event.timestampUnixSeconds;
    payload["summary"] = event.ruleName + ": " + event.metric + " " +
                         event.condition + " " +
                         std::to_string(event.threshold) + " (value=" +
                         std::to_string(event.value) + ")";
    auto req = HttpRequest::newHttpJsonRequest(std::move(payload));
    req->setMethod(Post);
    req->setPath(std::move(path));
    for (const auto &kv : query)
        req->setQueryParameter(kv.first, kv.second);
    const std::string ruleName = event.ruleName;
    iter->second->sendRequest(
        req,
        [ruleName](ReqResult result, const HttpResponsePtr &resp) {
            const int status =
                resp ? static_cast<int>(resp->statusCode()) : 0;
            if (result != ReqResult::Ok || status < 200 || status >= 300)
            {
                LOG_ERROR << "Alerting: webhook delivery failed for rule '"
                          << ruleName << "' (result="
                          << static_cast<int>(result)
                          << ", status=" << status << ")";
            }
        },
        webhookTimeoutSeconds_);
}
