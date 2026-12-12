#include <drogon/HttpAppFramework.h>
#include <drogon/nosql/RedisClient.h>
#include <drogon/orm/DbClient.h>
#include <drogon/plugins/HealthCheck.h>
#include <trantor/net/EventLoop.h>
#include <atomic>
#include <map>
#include <utility>

using namespace drogon;
using namespace drogon::plugin;

namespace
{
constexpr int kDefaultTimeoutMs = 1000;
constexpr int kMaxTimeoutMs = 60000;
constexpr std::size_t kMaxDetailLen = 512;

// State of one in-flight readiness evaluation. All fields except
// the callback move-out are guarded by mutex. The evaluation is
// finished exactly once: either when the last checker reports, or
// when the deadline timer fires, whichever comes first. Late
// completions after the deadline are dropped, so a slow dependency
// cannot complete the response twice.
struct ReadinessState
{
    std::mutex mutex;
    std::map<std::string, std::pair<bool, std::string>> results;
    std::vector<std::string> names;
    std::size_t pending{0};
    bool finished{false};
    std::function<void(const HttpResponsePtr &)> callback;
};

std::string truncateDetail(std::string detail)
{
    if (detail.size() > kMaxDetailLen)
    {
        detail.resize(kMaxDetailLen);
    }
    return detail;
}

// Completes the state if every checker has reported, or if this
// call is the deadline firing. The response callback is invoked
// after the lock is released; it is moved out of the state under
// the lock so it can never run twice.
void tryFinish(const std::shared_ptr<ReadinessState> &state, bool timedOut)
{
    std::function<void(const HttpResponsePtr &)> callback;
    HttpResponsePtr resp;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->finished)
        {
            return;
        }
        if (!timedOut && state->pending > 0)
        {
            return;
        }
        state->finished = true;
        callback = std::move(state->callback);

        Json::Value checks(Json::objectValue);
        bool allOk = true;
        for (const auto &name : state->names)
        {
            Json::Value entry(Json::objectValue);
            auto iter = state->results.find(name);
            if (iter == state->results.end())
            {
                entry["status"] = "fail";
                entry["detail"] = "timeout";
                allOk = false;
            }
            else
            {
                entry["status"] = iter->second.first ? "ok" : "fail";
                entry["detail"] = iter->second.second;
                if (!iter->second.first)
                {
                    allOk = false;
                }
            }
            checks[name] = std::move(entry);
        }

        Json::Value body(Json::objectValue);
        body["status"] = allOk ? "ok" : "error";
        body["checks"] = std::move(checks);
        resp = HttpResponse::newHttpJsonResponse(body);
        resp->setStatusCode(allOk ? k200OK : k503ServiceUnavailable);
        resp->addHeader("Cache-Control", "no-store");
    }
    if (callback)
    {
        callback(resp);
    }
}

void recordCompletion(const std::shared_ptr<ReadinessState> &state,
                      const std::string &name,
                      bool ok,
                      std::string detail)
{
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->finished)
        {
            return;
        }
        state->results[name] = std::make_pair(ok, truncateDetail(
                                                     std::move(detail)));
        if (state->pending > 0)
        {
            --state->pending;
        }
    }
    tryFinish(state, false);
}

std::string readPath(const Json::Value &config,
                     const char *key,
                     const std::string &fallback)
{
    if (!config.isMember(key))
    {
        return fallback;
    }
    const auto &value = config[key];
    if (!value.isString())
    {
        LOG_ERROR << "HealthCheck: config '" << key
                  << "' must be a string, using '" << fallback << "'";
        return fallback;
    }
    auto path = value.asString();
    if (path.empty() || path.front() != '/')
    {
        LOG_ERROR << "HealthCheck: config '" << key << "' value '" << path
                  << "' must be non-empty and start with '/', using '"
                  << fallback << "'";
        return fallback;
    }
    return path;
}

int readTimeoutMs(const Json::Value &config)
{
    if (!config.isMember("timeout_ms"))
    {
        return kDefaultTimeoutMs;
    }
    const auto &value = config["timeout_ms"];
    if (!value.isNumeric())
    {
        LOG_ERROR << "HealthCheck: config 'timeout_ms' must be a number, "
                     "using "
                  << kDefaultTimeoutMs;
        return kDefaultTimeoutMs;
    }
    auto ms = value.asInt64();
    if (ms <= 0)
    {
        LOG_WARN << "HealthCheck: config 'timeout_ms' must be positive ("
                 << ms << "), using " << kDefaultTimeoutMs;
        return kDefaultTimeoutMs;
    }
    if (ms > kMaxTimeoutMs)
    {
        LOG_WARN << "HealthCheck: config 'timeout_ms' (" << ms
                 << ") exceeds the maximum, clamping to " << kMaxTimeoutMs;
        return kMaxTimeoutMs;
    }
    return static_cast<int>(ms);
}

std::vector<std::string> readNameList(const Json::Value &config,
                                      const char *key)
{
    std::vector<std::string> names;
    if (!config.isMember(key))
    {
        return names;
    }
    const auto &value = config[key];
    if (value.isString())
    {
        auto name = value.asString();
        if (!name.empty())
        {
            names.push_back(std::move(name));
        }
        else
        {
            LOG_ERROR << "HealthCheck: config '" << key
                      << "' contains an empty client name, skipping it";
        }
        return names;
    }
    if (!value.isArray())
    {
        LOG_ERROR << "HealthCheck: config '" << key
                  << "' must be a string or an array of strings";
        return names;
    }
    for (const auto &element : value)
    {
        if (!element.isString())
        {
            LOG_ERROR << "HealthCheck: config '" << key
                      << "' entries must be strings, skipping entry";
            continue;
        }
        auto name = element.asString();
        if (name.empty())
        {
            LOG_ERROR << "HealthCheck: config '" << key
                      << "' contains an empty client name, skipping it";
            continue;
        }
        names.push_back(std::move(name));
    }
    return names;
}
}  // namespace

HealthCheck::AsyncChecker HealthCheck::makeDbChecker(std::string clientName)
{
    return [clientName](AsyncCompletion done) {
        auto &framework = drogon::app();
        // hasDbClient guards the asserting getDbClient lookup, so a
        // mistyped name in config fails this check instead of
        // aborting the process.
        if (!framework.hasDbClient(clientName))
        {
            done(false, "db client not found: " + clientName);
            return;
        }
        auto client = framework.getDbClient(clientName);
        if (!client)
        {
            done(false, "db client not found: " + clientName);
            return;
        }
        client->execSqlAsync(
            "SELECT 1",
            [done](const orm::Result &) { done(true, std::string()); },
            [clientName, done](const orm::DrogonDbException &e) {
                LOG_ERROR << "HealthCheck db checker 'db:" << clientName
                          << "' failed: " << e.base().what();
                done(false, "database error");
            });
    };
}

HealthCheck::AsyncChecker HealthCheck::makeRedisChecker(
    std::string clientName)
{
    return [clientName](AsyncCompletion done) {
#ifdef USE_REDIS
        // NOTE: the framework has no hasRedisClient() guard, and
        // RedisClientManager::getRedisClient asserts that the name
        // exists. In assert-enabled builds a wrong name aborts here
        // before the null check below can run. Keep check_redis
        // names in sync with the configured Redis clients.
        auto client = drogon::app().getRedisClient(clientName);
        if (!client)
        {
            done(false, "redis client not found: " + clientName);
            return;
        }
        client->execCommandAsync(
            [done](const nosql::RedisResult &result) {
                bool ok = false;
                std::string detail;
                try
                {
                    if (result.type() == nosql::RedisResultType::kStatus ||
                        result.type() == nosql::RedisResultType::kString)
                    {
                        ok = result.asString() == "PONG";
                        if (!ok)
                        {
                            detail = "unexpected reply";
                        }
                    }
                    else
                    {
                        detail = "unexpected reply type";
                    }
                }
                catch (const std::exception &e)
                {
                    LOG_ERROR << "HealthCheck redis checker got an "
                                 "unparsable PING reply: "
                              << e.what();
                    detail = "redis error";
                }
                done(ok, std::move(detail));
            },
            [clientName, done](const nosql::RedisException &e) {
                LOG_ERROR << "HealthCheck redis checker 'redis:"
                          << clientName << "' failed: " << e.what();
                done(false, "redis error");
            },
            "PING");
#else
        (void)clientName;
        done(false, "redis not compiled in");
#endif
    };
}

void HealthCheck::initAndStart(const Json::Value &config)
{
    livenessPath_ = readPath(config, "liveness_path", "/healthz");
    readinessPath_ = readPath(config, "readiness_path", "/readyz");
    timeoutMs_ = readTimeoutMs(config);
    const bool samePath = livenessPath_ == readinessPath_;
    if (samePath)
    {
        LOG_ERROR << "HealthCheck: liveness_path and readiness_path are "
                     "both '"
                  << livenessPath_
                  << "'; the readiness route will not be registered";
    }

    auto dbNames = readNameList(config, "check_db");
    for (auto &name : dbNames)
    {
        upsertChecker("db:" + name, makeDbChecker(name));
    }
    auto redisNames = readNameList(config, "check_redis");
    for (auto &name : redisNames)
    {
        upsertChecker("redis:" + name, makeRedisChecker(name));
    }
#ifndef USE_REDIS
    if (!redisNames.empty())
    {
        LOG_WARN << "HealthCheck: check_redis is configured but this "
                    "drogon build has no Redis support (USE_REDIS is "
                    "not defined); redis checks will report "
                    "'redis not compiled in'";
    }
#endif

    auto &framework = drogon::app();
    std::weak_ptr<HealthCheck> weakPtr = shared_from_this();

    framework.registerHandler(
        livenessPath_,
        [weakPtr](const HttpRequestPtr &req,
                  std::function<void(const HttpResponsePtr &)> &&callback) {
            if (!weakPtr.lock())
            {
                callback(HttpResponse::newNotFoundResponse(req));
                return;
            }
            Json::Value body(Json::objectValue);
            body["status"] = "ok";
            auto resp = HttpResponse::newHttpJsonResponse(body);
            resp->addHeader("Cache-Control", "no-store");
            callback(resp);
        },
        {Get, Head},
        "HealthCheck.liveness");

    if (!samePath)
    {
        framework.registerHandler(
            readinessPath_,
            [weakPtr](const HttpRequestPtr &req,
                      std::function<void(const HttpResponsePtr &)> &&cb) {
                auto thisPtr = weakPtr.lock();
                if (!thisPtr)
                {
                    cb(HttpResponse::newNotFoundResponse(req));
                    return;
                }
                thisPtr->handleReadiness(
                    std::function<void(const HttpResponsePtr &)>(
                        std::move(cb)));
            },
            {Get, Head},
            "HealthCheck.readiness");
    }

    LOG_TRACE << "HealthCheck: liveness=" << livenessPath_
              << " readiness=" << readinessPath_
              << " timeout_ms=" << timeoutMs_
              << " checkers=" << checkerNames().size();
}

void HealthCheck::shutdown()
{
    clearCheckers();
    LOG_TRACE << "HealthCheck plugin is shutdown!";
}

void HealthCheck::upsertChecker(std::string name, AsyncChecker checker)
{
    if (name.empty() || !checker)
    {
        LOG_ERROR << "HealthCheck: ignoring checker with empty name or "
                     "empty function";
        return;
    }
    std::lock_guard<std::mutex> lock(checkersMutex_);
    for (auto &entry : checkers_)
    {
        if (entry.name == name)
        {
            entry.run = std::move(checker);
            return;
        }
    }
    checkers_.push_back(
        CheckerEntry{std::move(name), std::move(checker)});
}

void HealthCheck::addChecker(const std::string &name, AsyncChecker checker)
{
    upsertChecker(name, std::move(checker));
}

void HealthCheck::addSyncChecker(const std::string &name, SyncChecker checker)
{
    if (!checker)
    {
        LOG_ERROR << "HealthCheck: ignoring sync checker '" << name
                  << "' with empty function";
        return;
    }
    AsyncChecker async =
        [name, checker](AsyncCompletion done) mutable {
            std::string detail;
            bool ok = false;
            try
            {
                ok = checker(detail);
            }
            catch (...)
            {
                LOG_ERROR << "HealthCheck sync checker '" << name
                          << "' threw an exception";
                done(false, "checker threw an exception");
                return;
            }
            done(ok, std::move(detail));
        };
    upsertChecker(name, std::move(async));
}

bool HealthCheck::removeChecker(const std::string &name)
{
    std::lock_guard<std::mutex> lock(checkersMutex_);
    for (auto iter = checkers_.begin(); iter != checkers_.end(); ++iter)
    {
        if (iter->name == name)
        {
            checkers_.erase(iter);
            return true;
        }
    }
    return false;
}

void HealthCheck::clearCheckers()
{
    std::lock_guard<std::mutex> lock(checkersMutex_);
    checkers_.clear();
}

std::vector<std::string> HealthCheck::checkerNames() const
{
    std::lock_guard<std::mutex> lock(checkersMutex_);
    std::vector<std::string> names;
    names.reserve(checkers_.size());
    for (const auto &entry : checkers_)
    {
        names.push_back(entry.name);
    }
    return names;
}

void HealthCheck::handleReadiness(
    std::function<void(const HttpResponsePtr &)> &&callback)
{
    std::vector<CheckerEntry> snapshot;
    {
        std::lock_guard<std::mutex> lock(checkersMutex_);
        snapshot = checkers_;
    }

    auto state = std::make_shared<ReadinessState>();
    state->callback = std::move(callback);
    state->pending = snapshot.size();
    state->names.reserve(snapshot.size());
    for (const auto &entry : snapshot)
    {
        state->names.push_back(entry.name);
    }

    auto *loop = drogon::app().getLoop();
    if (loop != nullptr && timeoutMs_ > 0)
    {
        // The timer is deliberately not cancelled when all checks
        // finish first: tryFinish is idempotent, the state is kept
        // alive by the timer capture until it fires (bounded by
        // timeoutMs_), and invalidating a timer from a database or
        // redis callback thread would cross loop threads.
        loop->runAfter(timeoutMs_ / 1000.0,
                       [state]() { tryFinish(state, true); });
    }
    else
    {
        LOG_ERROR << "HealthCheck: no app event loop for the readiness "
                     "deadline timer";
    }

    for (auto &entry : snapshot)
    {
        auto called = std::make_shared<std::atomic<bool>>(false);
        AsyncCompletion completion =
            [state, name = entry.name, called](bool ok,
                                               std::string detail) mutable {
                if (called->exchange(true))
                {
                    return;
                }
                recordCompletion(state, name, ok, std::move(detail));
            };
        try
        {
            entry.run(completion);
        }
        catch (...)
        {
            LOG_ERROR << "HealthCheck checker '" << entry.name
                      << "' threw an exception";
            completion(false, "checker threw an exception");
        }
    }

    // Covers the empty-registry case; a no-op otherwise.
    tryFinish(state, false);
}
