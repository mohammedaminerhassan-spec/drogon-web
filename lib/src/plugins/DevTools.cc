#include <drogon/plugins/DevTools.h>

#include <drogon/HttpAppFramework.h>
#include <drogon/utils/Utilities.h>
#include <ultrantor/net/EventLoop.h>
#include <ultrantor/utils/Logger.h>

#include <algorithm>
#include <any>
#include <array>
#include <chrono>
#include <cmath>
#include <ctime>
#include <tuple>
#include <utility>

using namespace drogon;
using namespace drogon::plugin;

namespace
{
constexpr std::array<double, DevTools::kBucketCount> kBucketBounds = {
    1.0, 5.0, 10.0, 25.0, 50.0, 100.0, 250.0, 1000.0, 0.0};
constexpr const char *kStartKey = "drogon.devtools.start_ns";
constexpr const char *kInFlightKey = "drogon.devtools.inflight";
constexpr size_t kMaxStatementBytes = 512;
constexpr size_t kMaxSqlRingSize = 4096;
constexpr size_t kMaxObservedRoutes = 1024;

std::string readConfigString(const JsonValue &config,
                             const char *key,
                             const std::string &fallback)
{
    if (!config.isMember(key))
        return fallback;
    const auto &value = config[key];
    if (!value.isString())
    {
        LOG_ERROR << "DevTools: config '" << key << "' must be a string";
        return fallback;
    }
    return value.asString();
}

bool readConfigBool(const JsonValue &config, const char *key, bool fallback)
{
    if (!config.isMember(key))
        return fallback;
    const auto &value = config[key];
    if (!value.isBool())
    {
        LOG_ERROR << "DevTools: config '" << key << "' must be a bool";
        return fallback;
    }
    return value.asBool();
}

std::string trimTrailingSlash(std::string path)
{
    while (path.size() > 1 && path.back() == '/')
        path.pop_back();
    return path;
}

// True when `path` is the base path itself or lies under it as a
// path segment. A raw string-prefix match would also capture sibling
// paths such as "/__devtoolsX" for base "/__devtools", exempting
// them from instrumentation.
bool isDevToolsPath(const std::string &path, const std::string &basePath)
{
    if (path.size() < basePath.size())
        return false;
    if (path.compare(0, basePath.size(), basePath) != 0)
        return false;
    return path.size() == basePath.size() || path[basePath.size()] == '/';
}

std::string truncateBytes(std::string text, size_t limit)
{
    if (text.size() > limit)
        text.resize(limit);
    return text;
}

bool parseEndpointAuthority(const std::string &endpoint,
                            std::string &clientHost,
                            std::string &pathPrefix)
{
    std::string_view rest;
    std::string scheme;
    if (endpoint.compare(0, 7, "http://") == 0)
    {
        scheme = "http";
        rest = std::string_view(endpoint).substr(7);
    }
    else if (endpoint.compare(0, 8, "https://") == 0)
    {
        scheme = "https";
        rest = std::string_view(endpoint).substr(8);
    }
    else
    {
        return false;
    }
    if (rest.empty())
        return false;
    const size_t slash = rest.find('/');
    std::string_view authority = rest;
    pathPrefix.clear();
    if (slash != std::string_view::npos)
    {
        authority = rest.substr(0, slash);
        pathPrefix.assign(rest.substr(slash));
    }
    if (authority.empty() ||
        authority.find('@') != std::string_view::npos ||
        authority.find_first_of(" \t\r\n") != std::string_view::npos)
    {
        return false;
    }
    clientHost = scheme + "://" + std::string(authority);
    if (!pathPrefix.empty() && pathPrefix.back() == '/')
        pathPrefix.pop_back();
    return true;
}

}

int64_t DevTools::nowUnixMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string DevTools::escapePromLabel(std::string_view value)
{
    std::string out;
    out.reserve(value.size());
    for (const char ch : value)
    {
        if (ch == '\\' || ch == '"')
        {
            out.push_back('\\');
            out.push_back(ch);
        }
        else if (ch == '\n')
        {
            out.append("\\n");
        }
        else
        {
            out.push_back(ch);
        }
    }
    return out;
}

double DevTools::bucketFor(double durationMs) const
{
    for (size_t i = 0; i + 1 < kBucketBounds.size(); ++i)
    {
        if (durationMs <= kBucketBounds[i])
            return kBucketBounds[i];
    }
    return 0.0;
}

void DevTools::initAndStart(const JsonValue &config)
{
    std::string configuredPath = readConfigString(config, "path", basePath_);
    if (configuredPath.empty() || configuredPath.front() != '/')
    {
        LOG_ERROR << "DevTools: config 'path' must start with '/', using '"
                  << basePath_ << "'";
    }
    else
    {
        basePath_ = trimTrailingSlash(std::move(configuredPath));
    }
    configToken_ = readConfigString(config, "token", "");
    configUsername_ = readConfigString(config, "username", "");
    configPassword_ = readConfigString(config, "password", "");
    otlpEndpoint_ = readConfigString(config, "otlp_endpoint", "");
    otlpPath_ = readConfigString(config, "otlp_path", otlpPath_);
    if (otlpPath_.empty() || otlpPath_.front() != '/')
        otlpPath_ = "/v1/metrics";

    if (config.isMember("otlp_interval_seconds"))
    {
        const auto &value = config["otlp_interval_seconds"];
        if (value.isNumeric() && value.asDouble() >= 1.0)
            otlpIntervalSeconds_ = value.asDouble();
        else
            LOG_ERROR << "DevTools: 'otlp_interval_seconds' must be >= 1";
    }
    if (config.isMember("sql_ring_size"))
    {
        const auto &value = config["sql_ring_size"];
        if (value.isNumeric() && value.asInt64() >= 1)
        {
            auto requested = static_cast<size_t>(value.asInt64());
            sqlRingSize_ = (std::min)(requested, kMaxSqlRingSize);
        }
        else
        {
            LOG_ERROR << "DevTools: 'sql_ring_size' must be positive";
        }
    }

    const bool wantEnabled = readConfigBool(config, "enabled", false);
    if (!wantEnabled)
    {
        LOG_WARN << "DevTools: disabled by default. Set config 'enabled' "
                    "to true or call enable() explicitly. No routes are "
                    "registered while disabled.";
        return;
    }
    if (!enable())
    {
        LOG_WARN << "DevTools: already enabled";
    }
}

void DevTools::shutdown()
{
    stopOtlpTimer();
    SqlTimingHookRegistry::instance().clearSink();
    LOG_TRACE << "DevTools plugin is shutdown. Registered routes remain "
                 "active until process exit.";
}

bool DevTools::enable()
{
    bool expected = false;
    if (!enabled_.compare_exchange_strong(expected, true,
                                          std::memory_order_acq_rel))
    {
        return false;
    }
    registerRoutes();
    SqlTimingHookRegistry::instance().setSink(shared_from_this());
    if (configToken_.empty() && configUsername_.empty())
    {
        std::lock_guard<std::mutex> lock(authMutex_);
        if (!authCallback_)
        {
            LOG_ERROR << "DevTools: enabled without token, basic auth, or "
                         "auth callback. All DevTools requests will be "
                         "rejected until authentication is configured.";
        }
    }
    startOtlpTimer();
    LOG_TRACE << "DevTools: enabled at " << basePath_;
    return true;
}

void DevTools::setAuthCallback(AuthCallback callback)
{
    std::lock_guard<std::mutex> lock(authMutex_);
    authCallback_ = std::move(callback);
}

void DevTools::setJobStatsProvider(JobStatsProvider provider)
{
    std::lock_guard<std::mutex> lock(providerMutex_);
    jobStatsProvider_ = std::move(provider);
}

void DevTools::setDeadLetterProvider(DeadLetterProvider provider)
{
    std::lock_guard<std::mutex> lock(providerMutex_);
    deadLetterProvider_ = std::move(provider);
}

void DevTools::setDeadLetterRetryCallback(DeadLetterRetryCallback callback)
{
    std::lock_guard<std::mutex> lock(providerMutex_);
    deadLetterRetry_ = std::move(callback);
}

#if defined(__cpp_impl_coroutine)
void DevTools::attachJobQueue(const jobs::JobQueuePtr &queue)
{
    std::lock_guard<std::mutex> lock(queueMutex_);
    jobQueue_ = queue;
}
#endif

bool DevTools::authorized(const HttpRequestPtr &req, std::string &reason) const
{
    AuthCallback callback;
    {
        std::lock_guard<std::mutex> lock(authMutex_);
        callback = authCallback_;
    }
    if (callback)
    {
        bool ok = false;
        try
        {
            ok = callback(req, reason);
        }
        catch (const std::exception &e)
        {
            reason = e.what();
            return false;
        }
        catch (...)
        {
            reason = "auth callback threw";
            return false;
        }
        if (!ok && reason.empty())
            reason = "denied by auth callback";
        return ok;
    }
    if (!configToken_.empty())
    {
        const std::string &presented = req->getHeader("x-devtools-token");
        if (!utils::constantTimeEqual(presented, configToken_))
        {
            reason = "missing or invalid token";
            return false;
        }
        return true;
    }
    if (!configUsername_.empty() || !configPassword_.empty())
    {
        if (configUsername_.empty() || configPassword_.empty())
        {
            reason = "incomplete basic auth configuration";
            return false;
        }
        const std::string &header = req->getHeader("authorization");
        if (header.compare(0, 6, "Basic ") != 0)
        {
            reason = "missing basic credentials";
            return false;
        }
        const std::string decoded =
            utils::base64Decode(std::string_view(header).substr(6));
        const size_t colon = decoded.find(':');
        if (colon == std::string::npos)
        {
            reason = "malformed basic credentials";
            return false;
        }
        const bool userOk = utils::constantTimeEqual(
            std::string_view(decoded).substr(0, colon), configUsername_);
        const bool passOk = utils::constantTimeEqual(
            std::string_view(decoded).substr(colon + 1), configPassword_);
        if (!userOk || !passOk)
        {
            reason = "invalid basic credentials";
            return false;
        }
        return true;
    }
    reason = "no authentication configured for DevTools";
    return false;
}

void DevTools::registerRoutes()
{
    auto &framework = drogon::app();
    std::weak_ptr<DevTools> weakPtr = shared_from_this();

    auto guard = [weakPtr](const HttpRequestPtr &req,
                           std::function<void(const HttpResponsePtr &)> &&cb,
                           const std::function<HttpResponsePtr(
                               DevTools &, const HttpRequestPtr &)> &fn) {
        auto self = weakPtr.lock();
        if (!self)
        {
            cb(HttpResponse::newNotFoundResponse(req));
            return;
        }
        std::string reason;
        if (!self->authorized(req, reason))
        {
            JsonValue body(JsonValue::Type::Object);
            body["error"] = "unauthorized";
            body["reason"] = reason;
            auto resp = HttpResponse::newHttpJsonResponse(std::move(body));
            resp->setStatusCode(k401Unauthorized);
            resp->addHeader("Cache-Control", "no-store");
            cb(resp);
            return;
        }
        HttpResponsePtr resp;
        try
        {
            resp = fn(*self, req);
        }
        catch (const std::exception &e)
        {
            LOG_ERROR << "DevTools handler failed: " << e.what();
            JsonValue body(JsonValue::Type::Object);
            body["error"] = "internal_error";
            resp = HttpResponse::newHttpJsonResponse(std::move(body));
            resp->setStatusCode(k500InternalServerError);
        }
        catch (...)
        {
            JsonValue body(JsonValue::Type::Object);
            body["error"] = "internal_error";
            resp = HttpResponse::newHttpJsonResponse(std::move(body));
            resp->setStatusCode(k500InternalServerError);
        }
        cb(resp);
    };

    framework.registerHandler(
        basePath_ + "/routes",
        [guard](const HttpRequestPtr &req,
                std::function<void(const HttpResponsePtr &)> &&cb) {
            guard(req, std::move(cb),
                  [](DevTools &self, const HttpRequestPtr &r) {
                      return self.handleRoutes(r);
                  });
        },
        {Get},
        "DevTools.routes");
    framework.registerHandler(
        basePath_ + "/jobs",
        [guard](const HttpRequestPtr &req,
                std::function<void(const HttpResponsePtr &)> &&cb) {
            guard(req, std::move(cb),
                  [](DevTools &self, const HttpRequestPtr &r) {
                      return self.handleJobs(r);
                  });
        },
        {Get},
        "DevTools.jobs");
    framework.registerHandler(
        basePath_ + "/jobs/dead-letter/retry",
        [guard](const HttpRequestPtr &req,
                std::function<void(const HttpResponsePtr &)> &&cb) {
            guard(req, std::move(cb),
                  [](DevTools &self, const HttpRequestPtr &r) {
                      return self.handleDeadLetterRetry(r);
                  });
        },
        {Post},
        "DevTools.jobs.deadLetterRetry");
    framework.registerHandler(
        basePath_ + "/sql",
        [guard](const HttpRequestPtr &req,
                std::function<void(const HttpResponsePtr &)> &&cb) {
            guard(req, std::move(cb), [](DevTools &self,
                                         const HttpRequestPtr &r) {
                return self.handleSql(r);
            });
        },
        {Get},
        "DevTools.sql");
    framework.registerHandler(
        basePath_ + "/metrics",
        [guard](const HttpRequestPtr &req,
                std::function<void(const HttpResponsePtr &)> &&cb) {
            guard(req, std::move(cb),
                  [](DevTools &self, const HttpRequestPtr &r) {
                      return self.handleMetrics(r);
                  });
        },
        {Get},
        "DevTools.metrics");

    framework.registerPreRoutingAdvice(
        [weakPtr](const HttpRequestPtr &req) {
            if (auto self = weakPtr.lock())
                self->onPreRouting(req);
        });
    framework.registerPostHandlingAdvice(
        [weakPtr](const HttpRequestPtr &req, const HttpResponsePtr &resp) {
            if (auto self = weakPtr.lock())
                self->onPostHandling(req, resp);
        });
}

void DevTools::onPreRouting(const HttpRequestPtr &req)
{
    if (!req)
        return;
    if (isDevToolsPath(req->getPath(), basePath_))
        return;
    req->attributes()->insert(
        kStartKey,
        std::any{std::chrono::duration_cast<std::chrono::nanoseconds>(
                     std::chrono::steady_clock::now().time_since_epoch())
                     .count()});
    req->attributes()->insert(kInFlightKey, std::any{true});
    inFlight_.fetch_add(1, std::memory_order_relaxed);
}

void DevTools::onPostHandling(const HttpRequestPtr &req,
                              const HttpResponsePtr &resp)
{
    if (!req)
        return;
    if (isDevToolsPath(req->getPath(), basePath_))
        return;
    recordObserved(req);
    requestCount_.fetch_add(1, std::memory_order_relaxed);

    if (req->attributes()->find(kInFlightKey))
    {
        req->attributes()->erase(kInFlightKey);
        const uint64_t before = inFlight_.load(std::memory_order_relaxed);
        if (before > 0)
            inFlight_.fetch_sub(1, std::memory_order_relaxed);
    }
    const int64_t startedNs = req->attributes()->get<int64_t>(kStartKey);
    if (startedNs > 0)
    {
        const int64_t nowNs =
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count();
        const double durationMs =
            static_cast<double>(nowNs - startedNs) / 1.0e6;
        if (durationMs >= 0.0)
        {
            const double bound = bucketFor(durationMs);
            size_t index = kBucketCount - 1;
            if (bound > 0.0)
            {
                for (size_t i = 0; i + 1 < kBucketCount; ++i)
                {
                    if (kBucketBounds[i] == bound)
                    {
                        index = i;
                        break;
                    }
                }
            }
            latencyBuckets_[index].fetch_add(1, std::memory_order_relaxed);
            latencyCount_.fetch_add(1, std::memory_order_relaxed);
            latencySumMs_ += durationMs;
        }
    }

    if (resp)
    {
        const int code = static_cast<int>(resp->statusCode());
        if (code >= 200 && code < 300)
            status2xx_.fetch_add(1, std::memory_order_relaxed);
        else if (code >= 400 && code < 500)
            status4xx_.fetch_add(1, std::memory_order_relaxed);
        else if (code >= 500 && code < 600)
            status5xx_.fetch_add(1, std::memory_order_relaxed);
        else
            statusOther_.fetch_add(1, std::memory_order_relaxed);
    }
}

void DevTools::recordObserved(const HttpRequestPtr &req)
{
    std::string pattern(req->matchedPathPattern());
    if (pattern.empty())
        return;
    std::string method = req->methodString() != nullptr
                             ? req->methodString()
                             : std::string{};
    std::lock_guard<std::mutex> lock(routesMutex_);
    const std::string key = method + " " + pattern;
    auto &entry = observedRoutes_[key];
    entry.pattern = pattern;
    entry.method = method;
    entry.hits += 1;
    entry.lastSeenUnixMs = nowUnixMs();
    if (observedRoutes_.size() > kMaxObservedRoutes)
    {
        const size_t target = kMaxObservedRoutes * 3 / 4;
        while (observedRoutes_.size() > target)
        {
            auto oldest = observedRoutes_.begin();
            for (auto it = observedRoutes_.begin();
                 it != observedRoutes_.end(); ++it)
            {
                if (it->second.lastSeenUnixMs <
                    oldest->second.lastSeenUnixMs)
                    oldest = it;
            }
            observedRoutes_.erase(oldest);
        }
    }
}

HttpResponsePtr DevTools::makeJson(JsonValue &&body, int statusCode) const
{
    auto resp = HttpResponse::newHttpJsonResponse(std::move(body));
    resp->setStatusCode(static_cast<HttpStatusCode>(statusCode));
    resp->addHeader("Cache-Control", "no-store");
    return resp;
}

HttpResponsePtr DevTools::handleRoutes(const HttpRequestPtr &req)
{
    (void)req;
    JsonValue body(JsonValue::Type::Object);
    JsonValue handlers(JsonValue::Type::Array);
    const auto infos = drogon::app().getHandlersInfo();
    for (const auto &info : infos)
    {
        JsonValue entry(JsonValue::Type::Object);
        entry["path"] = std::get<0>(info);
        entry["method"] = std::string(to_string_view(std::get<1>(info)));
        entry["handler"] = std::get<2>(info);
        handlers.append(std::move(entry));
    }
    body["handlers"] = std::move(handlers);

    JsonValue observed(JsonValue::Type::Array);
    {
        std::lock_guard<std::mutex> lock(routesMutex_);
        for (const auto &kv : observedRoutes_)
        {
            JsonValue entry(JsonValue::Type::Object);
            entry["path"] = kv.second.pattern;
            entry["method"] = kv.second.method;
            entry["hits"] = JsonValue(kv.second.hits);
            entry["lastSeenUnixMs"] = JsonValue(kv.second.lastSeenUnixMs);
            observed.append(std::move(entry));
        }
    }
    body["observed"] = std::move(observed);
    body["handlerCount"] = JsonValue(static_cast<uint64_t>(infos.size()));
    return makeJson(std::move(body), 200);
}

JsonValue DevTools::buildStatsJson() const
{
    JsonValue body(JsonValue::Type::Object);
    body["requestsTotal"] = JsonValue(requestCount_.load());
    body["inFlight"] = JsonValue(inFlight_.load());
    body["status2xx"] = JsonValue(status2xx_.load());
    body["status4xx"] = JsonValue(status4xx_.load());
    body["status5xx"] = JsonValue(status5xx_.load());
    body["statusOther"] = JsonValue(statusOther_.load());
    body["connections"] =
        JsonValue(static_cast<int64_t>(drogon::app().getConnectionCount()));
    body["latencyCount"] = JsonValue(latencyCount_.load());
    body["latencySumMs"] = JsonValue(latencySumMs_.load());
    return body;
}

HttpResponsePtr DevTools::handleJobs(const HttpRequestPtr &req)
{
    (void)req;
    JsonValue body(JsonValue::Type::Object);
    bool attached = false;

    JobStatsProvider statsProvider;
    DeadLetterProvider deadProvider;
    {
        std::lock_guard<std::mutex> lock(providerMutex_);
        statsProvider = jobStatsProvider_;
        deadProvider = deadLetterProvider_;
    }
    if (statsProvider)
    {
        try
        {
            body["stats"] = statsProvider();
            attached = true;
        }
        catch (const std::exception &e)
        {
            body["statsError"] = e.what();
        }
    }

#if defined(__cpp_impl_coroutine)
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        if (jobQueue_)
        {
            JsonValue stats(JsonValue::Type::Object);
            stats["running"] = jobQueue_->running();
            stats["enqueued"] = JsonValue(jobQueue_->enqueuedCount());
            stats["completed"] = JsonValue(jobQueue_->completedCount());
            stats["failed"] = JsonValue(jobQueue_->failedCount());
            stats["deadLettered"] =
                JsonValue(jobQueue_->deadLetteredCount());
            body["queue"] = std::move(stats);
            attached = true;
        }
    }
#endif

    if (deadProvider)
    {
        try
        {
            JsonValue dead(JsonValue::Type::Array);
            for (auto &entry : deadProvider())
                dead.append(std::move(entry));
            body["deadLetters"] = std::move(dead);
        }
        catch (const std::exception &e)
        {
            body["deadLettersError"] = e.what();
        }
    }
    else
    {
        body["deadLettersAvailable"] = false;
        body["deadLettersNote"] =
            "JobQueue public API exposes counters only. Supply a dead "
            "letter provider from the owning MemoryJobStore to list "
            "entries.";
    }
    body["devtools"] = buildStatsJson();
    body["available"] = attached;
    if (!attached)
    {
        body["note"] =
            "No JobQueue is attached. Call attachJobQueue() or "
            "setJobStatsProvider() from application wiring.";
    }
    return makeJson(std::move(body), 200);
}

HttpResponsePtr DevTools::handleDeadLetterRetry(const HttpRequestPtr &req)
{
    DeadLetterRetryCallback retry;
    {
        std::lock_guard<std::mutex> lock(providerMutex_);
        retry = deadLetterRetry_;
    }
    if (!retry)
    {
        JsonValue body(JsonValue::Type::Object);
        body["error"] = "not_implemented";
        body["detail"] =
            "Dead letter retry needs an application supplied callback. "
            "JobQueue public API has no dead letter requeue operation.";
        return makeJson(std::move(body), 501);
    }
    std::string jobId = req->getParameter("id");
    if (jobId.empty())
    {
        const auto &json = req->getJsonObject();
        if (json && json->isObject() && json->isMember("id") &&
            (*json)["id"].isString())
        {
            jobId = (*json)["id"].asString();
        }
    }
    if (jobId.empty())
    {
        JsonValue body(JsonValue::Type::Object);
        body["error"] = "invalid_request";
        body["detail"] = "Query parameter 'id' or JSON field 'id' is "
                         "required.";
        return makeJson(std::move(body), 400);
    }
    std::string error;
    bool ok = false;
    try
    {
        ok = retry(jobId, error);
    }
    catch (const std::exception &e)
    {
        error = e.what();
    }
    JsonValue body(JsonValue::Type::Object);
    body["ok"] = ok;
    if (!ok)
        body["error"] = error.empty() ? "retry_failed" : error;
    return makeJson(std::move(body), ok ? 200 : 500);
}

void DevTools::record(const SqlTimingSample &sample)
{
    SqlEntry entry;
    entry.clientName = truncateBytes(sample.clientName, 128);
    entry.statement = truncateBytes(sample.statement, kMaxStatementBytes);
    entry.durationMs = sample.durationMilliSeconds.count();
    if (!(entry.durationMs >= 0.0) || !std::isfinite(entry.durationMs))
        entry.durationMs = 0.0;
    entry.ok = sample.ok;
    entry.recordedUnixMs = nowUnixMs();
    std::lock_guard<std::mutex> lock(sqlMutex_);
    sqlRing_.push_back(std::move(entry));
    while (sqlRing_.size() > sqlRingSize_)
        sqlRing_.pop_front();
}

std::vector<SqlTimingSample> DevTools::sqlSamples() const
{
    std::vector<SqlTimingSample> out;
    std::lock_guard<std::mutex> lock(sqlMutex_);
    out.reserve(sqlRing_.size());
    for (const auto &entry : sqlRing_)
    {
        SqlTimingSample sample;
        sample.clientName = entry.clientName;
        sample.statement = entry.statement;
        sample.durationMilliSeconds =
            std::chrono::duration<double, std::milli>(entry.durationMs);
        sample.ok = entry.ok;
        out.push_back(std::move(sample));
    }
    return out;
}

HttpResponsePtr DevTools::handleSql(const HttpRequestPtr &req)
{
    (void)req;
    JsonValue body(JsonValue::Type::Object);
    JsonValue samples(JsonValue::Type::Array);
    {
        std::lock_guard<std::mutex> lock(sqlMutex_);
        for (const auto &entry : sqlRing_)
        {
            JsonValue item(JsonValue::Type::Object);
            item["client"] = entry.clientName;
            item["statement"] = entry.statement;
            item["durationMs"] = JsonValue(entry.durationMs);
            item["ok"] = entry.ok;
            item["recordedUnixMs"] = JsonValue(entry.recordedUnixMs);
            samples.append(std::move(item));
        }
        body["count"] = JsonValue(static_cast<uint64_t>(sqlRing_.size()));
    }
    body["samples"] = std::move(samples);
    body["note"] =
        "Entries exist only when an ORM execution path calls the "
        "SqlTimingHookRegistry sink. See SqlTimingHook.h.";
    return makeJson(std::move(body), 200);
}

HttpResponsePtr DevTools::handleMetrics(const HttpRequestPtr &req)
{
    (void)req;
    auto resp = HttpResponse::newHttpResponse();
    resp->setBody(exportPrometheus());
    resp->setContentTypeCode(CT_TEXT_PLAIN);
    resp->addHeader("Cache-Control", "no-store");
    return resp;
}

std::string DevTools::exportPrometheus() const
{
    std::string out;
    out.append("# HELP drogon_devtools_requests_total Requests observed "
               "by the DevTools plugin.\n");
    out.append("# TYPE drogon_devtools_requests_total counter\n");
    out.append("drogon_devtools_requests_total ");
    out.append(std::to_string(requestCount_.load()));
    out.push_back('\n');

    out.append("# TYPE drogon_devtools_status_total counter\n");
    out.append("drogon_devtools_status_total{class=\"2xx\"} ");
    out.append(std::to_string(status2xx_.load()));
    out.push_back('\n');
    out.append("drogon_devtools_status_total{class=\"4xx\"} ");
    out.append(std::to_string(status4xx_.load()));
    out.push_back('\n');
    out.append("drogon_devtools_status_total{class=\"5xx\"} ");
    out.append(std::to_string(status5xx_.load()));
    out.push_back('\n');
    out.append("drogon_devtools_status_total{class=\"other\"} ");
    out.append(std::to_string(statusOther_.load()));
    out.push_back('\n');

    out.append("# HELP drogon_devtools_inflight Requests between "
               "pre-routing and post-handling advice.\n");
    out.append("# TYPE drogon_devtools_inflight gauge\n");
    out.append("drogon_devtools_inflight ");
    out.append(std::to_string(inFlight_.load()));
    out.push_back('\n');

    out.append("# HELP drogon_devtools_connections Open TCP connections "
               "reported by the framework.\n");
    out.append("# TYPE drogon_devtools_connections gauge\n");
    out.append("drogon_devtools_connections ");
    out.append(std::to_string(drogon::app().getConnectionCount()));
    out.push_back('\n');

    out.append("# HELP drogon_devtools_request_duration_ms Request "
               "latency histogram in milliseconds.\n");
    out.append("# TYPE drogon_devtools_request_duration_ms histogram\n");
    uint64_t cumulative = 0;
    for (size_t i = 0; i < kBucketCount; ++i)
    {
        cumulative += latencyBuckets_[i].load(std::memory_order_relaxed);
        const std::string le =
            (i + 1 == kBucketCount)
                ? "+Inf"
                : std::to_string(kBucketBounds[i]);
        out.append("drogon_devtools_request_duration_ms_bucket{le=\"");
        out.append(le);
        out.append("\"} ");
        out.append(std::to_string(cumulative));
        out.push_back('\n');
    }
    out.append("drogon_devtools_request_duration_ms_sum ");
    out.append(std::to_string(latencySumMs_.load()));
    out.push_back('\n');
    out.append("drogon_devtools_request_duration_ms_count ");
    out.append(std::to_string(latencyCount_.load()));
    out.push_back('\n');
    return out;
}

std::string DevTools::buildOtlpPayload() const
{
    JsonValue root(JsonValue::Type::Object);
    JsonValue resourceMetrics(JsonValue::Type::Array);

    JsonValue resource(JsonValue::Type::Object);
    JsonValue attrs(JsonValue::Type::Array);
    {
        JsonValue attr(JsonValue::Type::Object);
        attr["key"] = "service.name";
        JsonValue value(JsonValue::Type::Object);
        value["stringValue"] = "drogon-devtools";
        attr["value"] = std::move(value);
        attrs.append(std::move(attr));
    }
    resource["attributes"] = std::move(attrs);
    resource["droppedAttributesCount"] = JsonValue(0);

    JsonValue scopeMetrics(JsonValue::Type::Object);
    JsonValue metrics(JsonValue::Type::Array);

    auto addSum = [&metrics](const std::string &name, uint64_t value) {
        JsonValue metric(JsonValue::Type::Object);
        metric["name"] = name;
        JsonValue sum(JsonValue::Type::Object);
        JsonValue points(JsonValue::Type::Array);
        JsonValue point(JsonValue::Type::Object);
        point["asInt"] = JsonValue(value);
        point["timeUnixNano"] =
            JsonValue(std::to_string(nowUnixMs() * 1000000LL));
        points.append(std::move(point));
        sum["dataPoints"] = std::move(points);
        sum["aggregationTemporality"] = JsonValue(2);
        sum["isMonotonic"] = JsonValue(true);
        metric["sum"] = std::move(sum);
        metrics.append(std::move(metric));
    };
    auto addGauge = [&metrics](const std::string &name, int64_t value) {
        JsonValue metric(JsonValue::Type::Object);
        metric["name"] = name;
        JsonValue gauge(JsonValue::Type::Object);
        JsonValue points(JsonValue::Type::Array);
        JsonValue point(JsonValue::Type::Object);
        point["asInt"] = JsonValue(value);
        point["timeUnixNano"] =
            JsonValue(std::to_string(nowUnixMs() * 1000000LL));
        points.append(std::move(point));
        gauge["dataPoints"] = std::move(points);
        metric["gauge"] = std::move(gauge);
        metrics.append(std::move(metric));
    };

    addSum("drogon_devtools_requests_total", requestCount_.load());
    addSum("drogon_devtools_status_2xx_total", status2xx_.load());
    addSum("drogon_devtools_status_4xx_total", status4xx_.load());
    addSum("drogon_devtools_status_5xx_total", status5xx_.load());
    addGauge("drogon_devtools_inflight",
             static_cast<int64_t>(inFlight_.load()));
    addGauge("drogon_devtools_connections",
             static_cast<int64_t>(drogon::app().getConnectionCount()));
    addGauge("drogon_devtools_latency_count_ms",
             static_cast<int64_t>(latencyCount_.load()));

    scopeMetrics["metrics"] = std::move(metrics);
    JsonValue scopes(JsonValue::Type::Array);
    scopes.append(std::move(scopeMetrics));

    JsonValue item(JsonValue::Type::Object);
    item["resource"] = std::move(resource);
    item["scopeMetrics"] = std::move(scopes);
    item["schemaUrl"] = "";
    resourceMetrics.append(std::move(item));

    root["resourceMetrics"] = std::move(resourceMetrics);
    return root.toJsonString();
}

void DevTools::flushOtlpOnce()
{
    if (otlpEndpoint_.empty())
        return;
    std::string clientHost;
    std::string pathPrefix;
    if (!parseEndpointAuthority(otlpEndpoint_, clientHost, pathPrefix))
    {
        LOG_ERROR << "DevTools: invalid otlp_endpoint '" << otlpEndpoint_
                  << "'";
        return;
    }
    HttpClientPtr client;
    {
        std::lock_guard<std::mutex> lock(otlpClientMutex_);
        if (!otlpClient_ || otlpClientEndpoint_ != clientHost)
        {
            otlpClient_ = HttpClient::newHttpClient(clientHost);
            otlpClientEndpoint_ = clientHost;
        }
        client = otlpClient_;
    }
    if (!client)
        return;
    auto request = HttpRequest::newHttpRequest();
    request->setMethod(Post);
    request->setPath(pathPrefix + otlpPath_);
    request->setContentTypeString("application/json");
    request->setBody(buildOtlpPayload());
    client->sendRequest(
        request,
        [](ReqResult result, const HttpResponsePtr &resp) {
            if (result != ReqResult::Ok || !resp ||
                static_cast<int>(resp->statusCode()) >= 300)
            {
                LOG_WARN << "DevTools: OTLP export failed, result="
                         << static_cast<int>(result);
            }
        },
        10.0);
}

void DevTools::startOtlpTimer()
{
    if (otlpEndpoint_.empty())
        return;
    auto *loop = drogon::app().getLoop();
    if (!loop)
    {
        LOG_ERROR << "DevTools: no app loop for the OTLP timer";
        return;
    }
    bool expected = false;
    if (!otlpTimerActive_.compare_exchange_strong(expected, true))
        return;
    std::weak_ptr<DevTools> weakPtr = shared_from_this();
    otlpTimerId_ = loop->runEvery(
        otlpIntervalSeconds_,
        [weakPtr]() {
            if (auto self = weakPtr.lock())
                self->flushOtlpOnce();
        });
}

void DevTools::stopOtlpTimer()
{
    bool expected = true;
    if (!otlpTimerActive_.compare_exchange_strong(expected, false))
        return;
    if (auto *loop = drogon::app().getLoop())
        loop->invalidateTimer(otlpTimerId_);
    otlpTimerId_ = 0;
}
namespace
{
struct RegistryHolder
{
    static SqlTimingHookRegistry &instance()
    {
        static SqlTimingHookRegistry registry;
        return registry;
    }
};
}

SqlTimingHookRegistry &SqlTimingHookRegistry::instance()
{
    return RegistryHolder::instance();
}

void SqlTimingHookRegistry::setSink(std::shared_ptr<SqlTimingSink> sink)
{
    std::lock_guard<std::mutex> lock(mutex_);
    sink_ = std::move(sink);
    hasSink_.store(sink_ != nullptr, std::memory_order_release);
}

void SqlTimingHookRegistry::clearSink()
{
    std::lock_guard<std::mutex> lock(mutex_);
    sink_.reset();
    hasSink_.store(false, std::memory_order_release);
}

std::shared_ptr<SqlTimingSink> SqlTimingHookRegistry::sink() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return sink_;
}

void SqlTimingHookRegistry::record(
    std::string_view clientName,
    std::string_view statement,
    std::chrono::duration<double, std::milli> duration,
    bool ok) const
{
    if (!hasSink())
        return;
    auto current = sink();
    if (!current)
        return;
    SqlTimingSample sample;
    sample.clientName = std::string(clientName);
    sample.statement = std::string(statement);
    sample.durationMilliSeconds = duration;
    sample.ok = ok;
    current->record(sample);
}
