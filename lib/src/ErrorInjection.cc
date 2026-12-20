#include <drogon/plugins/ErrorInjection.h>

#include <drogon/HttpAppFramework.h>
#include <drogon/utils/Utilities.h>
#include <ultrantor/net/EventLoop.h>
#include <ultrantor/net/TcpConnection.h>
#include <ultrantor/utils/Logger.h>
#include <algorithm>
#include <cctype>
#include <cstring>
#include <utility>

namespace
{
using drogon::JsonValue;
constexpr int kDefaultMaxDelayMs = 5000;
constexpr int kHardMaxDelayMs = 5000;
bool isSafeToken(const std::string &value)
{
    if (value.empty() || value.size() > 128)
        return false;
    for (const unsigned char c : value)
    {
        if (c <= 0x20 || c == 0x7f || c == ':' || c == '"')
            return false;
    }
    return true;
}

std::string toLowerString(std::string value)
{
    std::transform(value.begin(),
                   value.end(),
                   value.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    return value;
}

bool readBool(const JsonValue &config,
              const char *key,
              bool fallback)
{
    if (!config.isMember(key))
        return fallback;
    const auto &value = config[key];
    if (!value.isBool())
    {
        LOG_ERROR << "ErrorInjection: config '" << key
                  << "' must be a boolean, using "
                  << (fallback ? "true" : "false");
        return fallback;
    }
    return value.asBool();
}

int readMaxDelayMs(const JsonValue &config)
{
    if (!config.isMember("max_delay_ms"))
        return kDefaultMaxDelayMs;
    const auto &value = config["max_delay_ms"];
    if (!value.isNumeric())
    {
        LOG_ERROR << "ErrorInjection: config 'max_delay_ms' must be "
                     "a number, using "
                  << kDefaultMaxDelayMs;
        return kDefaultMaxDelayMs;
    }
    const auto ms = value.asInt64();
    if (ms < 0)
    {
        LOG_WARN << "ErrorInjection: config 'max_delay_ms' (" << ms
                 << ") is negative, using " << kDefaultMaxDelayMs;
        return kDefaultMaxDelayMs;
    }
    if (ms > kHardMaxDelayMs)
    {
        LOG_WARN << "ErrorInjection: config 'max_delay_ms' (" << ms
                 << ") exceeds the hard ceiling, clamping to "
                 << kHardMaxDelayMs;
        return kHardMaxDelayMs;
    }
    return static_cast<int>(ms);
}

bool startsWith(const std::string &value, const std::string &prefix)
{
    return value.size() >= prefix.size() &&
           value.compare(0, prefix.size(), prefix) == 0;
}
bool secureUniform(double &out)
{
    std::uint64_t raw = 0;
    if (!drogon::utils::secureRandomBytes(&raw, sizeof(raw)))
        return false;
    out = static_cast<double>(raw >> 11) * (1.0 / 9007199254740992.0);
    return true;
}
}

namespace drogon
{
namespace plugin
{

bool ErrorInjection::validateRule(const Rule &rule,
                                  std::string &reason) const
{
    if (!isSafeToken(rule.name))
    {
        reason = "rule name is empty, over 128 bytes, or contains "
                 "spaces/control characters/':'/'\"'";
        return false;
    }
    if (rule.headerName.empty() && rule.pathPrefix.empty())
    {
        reason = "rule '" + rule.name +
                 "' has no match condition (header_name or "
                 "path_prefix required)";
        return false;
    }
    if (!rule.headerName.empty() && !isSafeToken(rule.headerName))
    {
        reason = "rule '" + rule.name + "' has an invalid header_name";
        return false;
    }
    if (!rule.pathPrefix.empty() && rule.pathPrefix.front() != '/')
    {
        reason = "rule '" + rule.name +
                 "' path_prefix must start with '/'";
        return false;
    }
    if (!(rule.probability >= 0.0) || rule.probability > 1.0)
    {
        reason = "rule '" + rule.name +
                 "' probability must be within [0, 1]";
        return false;
    }
    if (rule.statusCode != 0 &&
        (rule.statusCode < 100 || rule.statusCode > 599))
    {
        reason = "rule '" + rule.name +
                 "' status_code must be 0 (unset) or within "
                 "[100, 599]";
        return false;
    }
    if (rule.abortConnection && rule.statusCode != 0)
    {
        reason = "rule '" + rule.name +
                 "' sets both abort_connection and status_code; "
                 "choose one";
        return false;
    }
    if (rule.delayMs < 0)
    {
        reason = "rule '" + rule.name + "' delay_ms is negative";
        return false;
    }
    return true;
}

bool ErrorInjection::addRule(Rule rule)
{
    rule.headerName = toLowerString(rule.headerName);
    const int ceiling = maxDelayMs_.load();
    if (rule.delayMs > ceiling)
        rule.delayMs = ceiling;
    std::string reason;
    if (!validateRule(rule, reason))
    {
        LOG_ERROR << "ErrorInjection: rejecting rule: " << reason;
        return false;
    }
    std::lock_guard<std::mutex> lock(rulesMutex_);
    for (auto &existing : rules_)
    {
        if (existing.name == rule.name)
        {
            existing = std::move(rule);
            return true;
        }
    }
    rules_.push_back(std::move(rule));
    return true;
}

bool ErrorInjection::removeRule(const std::string &name)
{
    std::lock_guard<std::mutex> lock(rulesMutex_);
    for (auto iter = rules_.begin(); iter != rules_.end(); ++iter)
    {
        if (iter->name == name)
        {
            rules_.erase(iter);
            return true;
        }
    }
    return false;
}

void ErrorInjection::clearRules()
{
    std::lock_guard<std::mutex> lock(rulesMutex_);
    rules_.clear();
}

std::vector<ErrorInjection::Rule> ErrorInjection::listRules() const
{
    std::lock_guard<std::mutex> lock(rulesMutex_);
    return rules_;
}

std::size_t ErrorInjection::ruleCount() const
{
    std::lock_guard<std::mutex> lock(rulesMutex_);
    return rules_.size();
}

void ErrorInjection::setEnabled(bool enabled)
{
    enabled_.store(enabled);
}

bool ErrorInjection::enabled() const
{
    return enabled_.load();
}

int ErrorInjection::maxDelayMs() const
{
    return maxDelayMs_.load();
}

void ErrorInjection::setMaxDelayMs(int maxDelayMs)
{
    if (maxDelayMs < 0)
        maxDelayMs = 0;
    if (maxDelayMs > kHardMaxDelayMs)
        maxDelayMs = kHardMaxDelayMs;
    maxDelayMs_.store(maxDelayMs);
}

bool ErrorInjection::isHardcodedExemptPath(const std::string &path)
{
    return path == "/healthz" || path == "/readyz" ||
           startsWith(path, "/healthz/") || startsWith(path, "/readyz/");
}

bool ErrorInjection::isExemptPath(const std::string &path) const
{
    if (isHardcodedExemptPath(path))
        return true;
    std::lock_guard<std::mutex> lock(rulesMutex_);
    for (const auto &prefix : exemptPaths_)
    {
        if (startsWith(path, prefix))
            return true;
    }
    return false;
}

bool ErrorInjection::matches(const Rule &rule, const HttpRequestPtr &req)
{
    if (!rule.pathPrefix.empty() &&
        !startsWith(req->path(), rule.pathPrefix))
    {
        return false;
    }
    if (!rule.headerName.empty())
    {
        const auto &headers = req->headers();
        const auto iter = headers.find(rule.headerName);
        if (iter == headers.end())
            return false;
        if (!rule.headerValue.empty())
        {
            const auto value =
                utils::trim(std::string_view(iter->second));
            if (value != std::string_view(rule.headerValue))
                return false;
        }
    }
    return true;
}

bool ErrorInjection::sample(double probability) const
{
    if (probability <= 0.0)
        return false;
    if (probability >= 1.0)
        return true;
    double draw = 0.0;
    if (!secureUniform(draw))
    {
        LOG_ERROR << "ErrorInjection: CSPRNG failure while "
                     "sampling a rule; failing closed (no "
                     "injection)";
        return false;
    }
    return draw < probability;
}

void ErrorInjection::onPreRouting(const HttpRequestPtr &req,
                                  AdviceCallback &&callback,
                                  AdviceChainCallback &&chain)
{
    if (!enabled_.load())
    {
        chain();
        return;
    }
    if (isExemptPath(req->path()))
    {
        chain();
        return;
    }
    Rule matched;
    bool hasMatch = false;
    {
        std::lock_guard<std::mutex> lock(rulesMutex_);
        for (const auto &rule : rules_)
        {
            if (matches(rule, req))
            {
                matched = rule;
                hasMatch = true;
                break;
            }
        }
    }
    if (!hasMatch)
    {
        chain();
        return;
    }
    matchedCount_.fetch_add(1, std::memory_order_relaxed);
    if (!sample(matched.probability))
    {
        chain();
        return;
    }
    injectedCount_.fetch_add(1, std::memory_order_relaxed);
    const int delayMs = matched.delayMs;
    const std::string ruleName = matched.name;
    LOG_WARN << "ErrorInjection: rule '" << ruleName
             << "' triggered for path " << req->path();
    auto finish = [req,
                   rule = std::move(matched),
                   callback = std::move(callback),
                   chain = std::move(chain)]() mutable {
        if (rule.abortConnection)
        {
            // ABORT SEMANTICS (deliberate): after forceClose() we call
            // NEITHER callback NOR chain(). The AOP advice chain keeps
            // the framework continuation (request + connection reply
            // callback) alive only inside the callback/chain closures
            // handed to this advice (see AOPAdvice.cc doAdviceChain);
            // when `finish` returns those closures are destroyed and
            // the request is released, so abandoning the chain here
            // leaks nothing. Do NOT "fix" this by also invoking
            // callback(): the connection is already closed and the
            // framework would attempt a send on a dead socket.
            bool closed = false;
            if (auto conn = req->getConnectionPtr().lock())
            {
                conn->forceClose();
                closed = true;
            }
            if (!closed)
            {
                auto resp = HttpResponse::newHttpResponse(
                    k503ServiceUnavailable, CT_NONE);
                resp->addHeader("Cache-Control", "no-store");
                resp->addHeader("X-Error-Injected", rule.name);
                resp->setCloseConnection(true);
                callback(std::move(resp));
            }
            return;
        }
        if (rule.statusCode != 0)
        {
            auto resp = HttpResponse::newHttpResponse(
                static_cast<HttpStatusCode>(rule.statusCode),
                CT_NONE);
            resp->addHeader("Cache-Control", "no-store");
            resp->addHeader("X-Error-Injected", rule.name);
            callback(std::move(resp));
            return;
        }
        chain();
    };

    if (delayMs <= 0)
    {
        finish();
        return;
    }
    auto *loop = app().getLoop();
    if (loop == nullptr)
    {
        LOG_ERROR << "ErrorInjection: no app event loop for the "
                     "delay timer; applying the fault without "
                     "delay for rule '"
                  << ruleName << "'";
        finish();
        return;
    }
    loop->runAfter(delayMs / 1000.0,
                   [finish = std::move(finish)]() mutable {
                       finish();
                   });
}

void ErrorInjection::initAndStart(const JsonValue &config)
{
    const JsonValue emptyObject(JsonValue::Type::Object);
    const JsonValue &cfg = config.isObject() ? config : emptyObject;
    if (!config.isNull() && !config.isObject())
    {
        LOG_ERROR << "ErrorInjection: plugin config must be an "
                     "object, using defaults (disabled, no rules)";
    }
    maxDelayMs_.store(readMaxDelayMs(cfg));
    {
        std::lock_guard<std::mutex> lock(rulesMutex_);
        exemptPaths_.clear();
        if (cfg.isMember("exempt_paths"))
        {
            const auto &value = cfg["exempt_paths"];
            if (value.isArray())
            {
                for (const auto &element : value)
                {
                    if (element.isString())
                    {
                        auto prefix = element.asString();
                        if (!prefix.empty() && prefix.front() == '/')
                            exemptPaths_.push_back(std::move(prefix));
                        else
                            LOG_ERROR << "ErrorInjection: "
                                         "exempt_paths entry '"
                                      << prefix
                                      << "' must start with '/', "
                                         "skipping it";
                    }
                    else
                    {
                        LOG_ERROR << "ErrorInjection: exempt_paths "
                                     "entries must be strings, "
                                     "skipping entry";
                    }
                }
            }
            else
            {
                LOG_ERROR << "ErrorInjection: config "
                             "'exempt_paths' must be an array";
            }
        }
    }
    if (cfg.isMember("rules"))
    {
        const auto &rulesValue = cfg["rules"];
        if (!rulesValue.isArray())
        {
            LOG_ERROR << "ErrorInjection: config 'rules' must be "
                         "an array";
        }
        else
        {
            for (const auto &entry : rulesValue)
            {
                if (!entry.isObject())
                {
                    LOG_ERROR << "ErrorInjection: rules entries "
                                 "must be objects, skipping entry";
                    continue;
                }
                Rule rule;
                const auto readStringField =
                    [&entry](const char *key) -> std::string {
                    if (!entry.isMember(key))
                        return std::string();
                    const auto &field = entry[key];
                    if (!field.isString())
                    {
                        LOG_ERROR << "ErrorInjection: rule field '"
                                  << key
                                  << "' must be a string, treating "
                                     "it as unset";
                        return std::string();
                    }
                    return field.asString();
                };
                rule.name = readStringField("name");
                rule.headerName = readStringField("header_name");
                rule.headerValue = readStringField("header_value");
                rule.pathPrefix = readStringField("path_prefix");
                if (entry.isMember("delay_ms") &&
                    entry["delay_ms"].isNumeric())
                    rule.delayMs =
                        static_cast<int>(entry["delay_ms"].asInt64());
                if (entry.isMember("status_code") &&
                    entry["status_code"].isNumeric())
                    rule.statusCode = static_cast<int>(
                        entry["status_code"].asInt64());
                if (entry.isMember("abort_connection") &&
                    entry["abort_connection"].isBool())
                    rule.abortConnection =
                        entry["abort_connection"].asBool();
                if (entry.isMember("probability") &&
                    entry["probability"].isNumeric())
                    rule.probability = entry["probability"].asDouble();
                if (!addRule(std::move(rule)))
                {
                    LOG_ERROR << "ErrorInjection: skipping invalid "
                                 "config rule (see above)";
                }
            }
        }
    }

    enabled_.store(readBool(cfg, "enabled", false));
    if (enabled_.load())
    {
        LOG_WARN << "ErrorInjection: ENABLED with " << ruleCount()
                 << " rule(s), max_delay_ms=" << maxDelayMs_.load()
                 << ". Fault injection is armed; see the plugin "
                    "documentation before exposing this service.";
    }
    else
    {
        LOG_TRACE << "ErrorInjection: disabled (default); "
                     "enable with config 'enabled': true or "
                     "setEnabled(true). rules="
                  << ruleCount();
    }

    std::weak_ptr<ErrorInjection> weakPtr = shared_from_this();
    app().registerPreRoutingAdvice(
        [weakPtr](const HttpRequestPtr &req, AdviceCallback &&callback,
                  AdviceChainCallback &&chain) {
            auto thisPtr = weakPtr.lock();
            if (!thisPtr)
            {
                chain();
                return;
            }
            thisPtr->onPreRouting(req,
                                  std::move(callback),
                                  std::move(chain));
        });
}

void ErrorInjection::shutdown()
{
    setEnabled(false);
    LOG_TRACE << "ErrorInjection plugin is shutdown!";
}

}
}
