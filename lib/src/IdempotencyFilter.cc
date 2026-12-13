#include <drogon/plugins/IdempotencyFilter.h>

#include <drogon/HttpAppFramework.h>
#include <drogon/JsonValue.h>
#include <drogon/nosql/RedisClient.h>
#include <drogon/security/Crypto.h>
#include <drogon/utils/LruCache.h>
#include <drogon/utils/Utilities.h>
#include <trantor/net/EventLoop.h>
#include <trantor/utils/Logger.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace drogon
{
namespace
{

// The capture/replay helpers below are used only by the coroutine
// invoke() path. Guarding them keeps the non-coroutine build free of
// unused-function warnings (which are errors under -Werror).
#if defined(__cpp_impl_coroutine)
struct CompletedRecord
{
    std::string fingerprint;
    int status{0};
    std::string contentType;
    std::string body;
    // Small allowlist of headers worth replaying verbatim.
    std::vector<std::pair<std::string, std::string>> headers;
};

struct InFlightEntry
{
    std::string fingerprint;
};

struct MemoryStore
{
    explicit MemoryStore(const IdempotencyFilter::Config &cfg)
        : completed(cfg.maxEntries,
                    0,
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        cfg.ttl))
    {
    }
    std::mutex mutex;
    utils::LruCache<std::string, CompletedRecord> completed;
    std::unordered_map<std::string, InFlightEntry> inflight;
};

MemoryStore &memoryStore(const IdempotencyFilter::Config &cfg)
{
    // Intentionally leaked singleton: configuration is process-wide
    // and fixed at startup (see IdempotencyFilter::setConfig), and
    // a static here avoids destruction-order issues with drogon's
    // own static teardown.
    static MemoryStore *store = new MemoryStore(cfg);
    return *store;
}
#endif  // defined(__cpp_impl_coroutine)

std::mutex &configMutex()
{
    static std::mutex mutex;
    return mutex;
}
std::shared_ptr<const IdempotencyFilter::Config> &configSlot()
{
    static std::shared_ptr<const IdempotencyFilter::Config> slot;
    return slot;
}

#if defined(__cpp_impl_coroutine)
bool isSafeMethod(HttpMethod method)
{
    return method == Get || method == Head || method == Options;
}

HttpResponsePtr makeJsonError(HttpStatusCode code,
                              const char *errorCode,
                              const char *message)
{
    JsonValue body(JsonValue::Type::Object);
    body["error"] = JsonValue(errorCode);
    body["message"] = JsonValue(message);
    auto resp = HttpResponse::newHttpJsonResponse(body);
    resp->setStatusCode(code);
    return resp;
}

HttpResponsePtr replayRecord(const CompletedRecord &record)
{
    auto resp = HttpResponse::newHttpResponse();
    resp->setStatusCode(static_cast<HttpStatusCode>(record.status));
    if (!record.contentType.empty())
        resp->setContentTypeString(record.contentType);
    for (const auto &header : record.headers)
        resp->addHeader(header.first, header.second);
    resp->setBody(record.body);
    resp->addHeader("X-Idempotency-Replayed", "true");
    return resp;
}

CompletedRecord captureRecord(const HttpResponsePtr &resp,
                              const std::string &fingerprint)
{
    CompletedRecord record;
    record.fingerprint = fingerprint;
    record.status = static_cast<int>(resp->statusCode());
    record.contentType = resp->getHeader("content-type");
    record.body = std::string(resp->getBody());
    for (const char *name : {"location", "etag", "cache-control"})
    {
        const auto &value = resp->getHeader(name);
        if (!value.empty())
            record.headers.emplace_back(name, value);
    }
    return record;
}

std::string scopedKey(const HttpRequestPtr &req, const std::string &key)
{
    const char *method = req->methodString();
    std::string scoped = method != nullptr ? method : "";
    scoped.push_back(' ');
    scoped.append(req->path());
    scoped.push_back(' ');
    scoped.append(key);
    return scoped;
}

std::string requestFingerprint(const HttpRequestPtr &req)
{
    // BLAKE3 over method + path + body: tight binding between key
    // and payload so a reused key with a different body is caught.
    std::string material;
    const char *method = req->methodString();
    if (method != nullptr)
        material.append(method);
    material.push_back(' ');
    material.append(req->path());
    material.push_back('\n');
    material.append(req->getBody());
    return security::blake3Hex(material);
}

enum class LookupState
{
    Found,
    Inflight,
    Missing
};

struct LookupResult
{
    LookupState state{LookupState::Missing};
    std::optional<CompletedRecord> record;
};

// --- In-memory backend (synchronous, wrapped as Task for symmetry) ---

LookupResult memoryLookup(MemoryStore &store, const std::string &key)
{
    std::lock_guard<std::mutex> lock(store.mutex);
    if (auto record = store.completed.get(key))
        return {LookupState::Found, std::move(*record)};
    if (store.inflight.find(key) != store.inflight.end())
        return {LookupState::Inflight, std::nullopt};
    return {};
}

bool memoryTryAcquireLeader(MemoryStore &store,
                            const std::string &key,
                            const std::string &fingerprint)
{
    std::lock_guard<std::mutex> lock(store.mutex);
    if (store.inflight.find(key) != store.inflight.end())
        return false;
    store.inflight.emplace(key, InFlightEntry{fingerprint});
    return true;
}

void memoryStoreCompleted(MemoryStore &store,
                          const std::string &key,
                          CompletedRecord &&record)
{
    std::lock_guard<std::mutex> lock(store.mutex);
    store.inflight.erase(key);
    store.completed.put(key, std::move(record));
}

void memoryRelease(MemoryStore &store, const std::string &key)
{
    std::lock_guard<std::mutex> lock(store.mutex);
    store.inflight.erase(key);
}

// --- Redis record (de)serialization -----------------------------------

constexpr std::string_view kRedisKeyPrefix = "drogon:idem:";

std::string redisRecordToJson(const std::string &fingerprint,
                              const CompletedRecord *done)
{
    JsonValue root(JsonValue::Type::Object);
    root["v"] = JsonValue(1);
    root["fp"] = JsonValue(fingerprint);
    if (done != nullptr)
    {
        root["state"] = JsonValue("done");
        root["status"] = JsonValue(done->status);
        root["ct"] = JsonValue(done->contentType);
        root["body"] = JsonValue(done->body);
        JsonValue headers(JsonValue::Type::Array);
        for (const auto &header : done->headers)
        {
            JsonValue pair(JsonValue::Type::Array);
            pair.append(JsonValue(header.first));
            pair.append(JsonValue(header.second));
            headers.append(std::move(pair));
        }
        root["headers"] = std::move(headers);
    }
    else
    {
        root["state"] = JsonValue("inflight");
    }
    return root.toJsonString();
}

std::optional<CompletedRecord> completedFromRedis(const JsonValue &root)
{
    if (!root.isObject() || !root.isMember("state") ||
        !root["state"].isString() || root["state"].asString() != "done" ||
        !root.isMember("status") || !root["status"].isNumeric() ||
        !root.isMember("fp") || !root["fp"].isString())
    {
        return std::nullopt;
    }
    CompletedRecord record;
    record.fingerprint = root["fp"].asString();
    record.status = root["status"].asInt();
    if (root.isMember("ct") && root["ct"].isString())
        record.contentType = root["ct"].asString();
    if (root.isMember("body") && root["body"].isString())
        record.body = root["body"].asString();
    if (root.isMember("headers") && root["headers"].isArray())
    {
        for (const auto &entry : root["headers"])
        {
            if (entry.isArray() && entry.size() == 2 &&
                entry[0].isString() && entry[1].isString())
            {
                record.headers.emplace_back(entry[0].asString(),
                                            entry[1].asString());
            }
        }
    }
    return record;
}

nosql::RedisClientPtr redisClientFor(
    const IdempotencyFilter::Config &cfg)
{
    if (cfg.redisClientName.empty())
        return nullptr;
    try
    {
        return drogon::app().getRedisClient(cfg.redisClientName);
    }
    catch (const std::exception &e)
    {
        LOG_ERROR << "IdempotencyFilter: redis client '"
                  << cfg.redisClientName << "' unavailable: " << e.what();
        return nullptr;
    }
}
#endif  // defined(__cpp_impl_coroutine)

}  // namespace

std::shared_ptr<const IdempotencyFilter::Config>
IdempotencyFilter::configSnapshot()
{
    std::lock_guard<std::mutex> lock(configMutex());
    return configSlot();
}

void IdempotencyFilter::setConfig(Config config)
{
    std::lock_guard<std::mutex> lock(configMutex());
    configSlot() = std::make_shared<const Config>(std::move(config));
}

IdempotencyFilter::Config IdempotencyFilter::config()
{
    if (auto snapshot = configSnapshot())
        return *snapshot;
    return {};
}

#if defined(__cpp_impl_coroutine)

Task<HttpResponsePtr> IdempotencyFilter::invoke(
    const HttpRequestPtr &req,
    MiddlewareNextAwaiter &&next)
{
    auto cfg = configSnapshot();
    if (!cfg || !cfg->enabled || isSafeMethod(req->method()))
    {
        co_return co_await next;
    }
    const std::string key =
        std::string(utils::trim(std::string_view(
            req->getHeader(cfg->headerName))));
    if (key.empty())
    {
        co_return co_await next;
    }
    if (key.size() > 255)
    {
        co_return makeJsonError(k400BadRequest,
                                "invalid_idempotency_key",
                                "Idempotency-Key is too long");
    }
    const std::string scope = scopedKey(req, key);
    const std::string fingerprint = requestFingerprint(req);
    const std::string redisKey = std::string(kRedisKeyPrefix) + scope;
    auto *loop = trantor::EventLoop::getEventLoopOfCurrentThread();
    const auto waitDeadline =
        std::chrono::steady_clock::now() + cfg->inFlightWaitTimeout;
    auto &store = memoryStore(*cfg);
    auto client = redisClientFor(*cfg);

    const auto lookupMemory = [&]() -> LookupResult {
        return memoryLookup(store, scope);
    };

    // Backend-neutral lookup returning Found/Inflight/Missing.
    auto lookup = [&]() -> Task<LookupResult> {
        if (client)
        {
            try
            {
                auto result = co_await client->execCommandCoro(
                    Deadline::none(), "GET %s", redisKey.c_str());
                if (result.isNil())
                    co_return LookupResult{};
                JsonValue root;
                if (JsonValue::tryParse(result.asString(), root) &&
                    root.isObject() && root.isMember("state") &&
                    root["state"].isString())
                {
                    const std::string state = root["state"].asString();
                    if (state == "done")
                    {
                        if (auto record = completedFromRedis(root))
                            co_return LookupResult{LookupState::Found,
                                                   std::move(*record)};
                    }
                    else if (state == "inflight")
                    {
                        co_return LookupResult{LookupState::Inflight,
                                               std::nullopt};
                    }
                }
                co_return lookupMemory();
            }
            catch (const std::exception &e)
            {
                LOG_ERROR << "IdempotencyFilter: redis GET failed ("
                          << e.what() << "); falling back to memory";
                client = nullptr;
                co_return lookupMemory();
            }
        }
        co_return lookupMemory();
    };

    for (;;)
    {
        auto found = co_await lookup();
        if (found.state == LookupState::Found && found.record)
        {
            if (found.record->fingerprint != fingerprint)
            {
                co_return makeJsonError(
                    k422UnprocessableEntity,
                    "idempotency_key_reuse",
                    "Idempotency-Key was already used with a different "
                    "request");
            }
            co_return replayRecord(*found.record);
        }
        if (found.state == LookupState::Missing)
        {
            if (client)
            {
                try
                {
                    const std::string marker =
                        redisRecordToJson(fingerprint, nullptr);
                    const std::string ttlSeconds = std::to_string(
                        (std::max)(int64_t{1}, (int64_t)cfg->ttl.count()));
                    auto result = co_await client->execCommandCoro(
                        Deadline::none(),
                        "SET %s %s NX EX %s",
                        redisKey.c_str(),
                        marker.c_str(),
                        ttlSeconds.c_str());
                    if (!result.isNil())
                    {
                        break;
                    }
                    continue;  // lost the race; loop to observe state
                }
                catch (const std::exception &e)
                {
                    LOG_ERROR << "IdempotencyFilter: redis SET NX failed ("
                              << e.what() << "); falling back to memory";
                    client = nullptr;
                }
            }
            if (memoryTryAcquireLeader(store, scope, fingerprint))
            {
                break;
            }
        }
        // In-flight (or lost the election): wait briefly, then retry
        // the lookup until the wait budget is exhausted.
        if (loop == nullptr ||
            std::chrono::steady_clock::now() >= waitDeadline)
        {
            co_return makeJsonError(
                k409Conflict,
                "idempotency_in_flight",
                "A request with this Idempotency-Key is already in "
                "flight");
        }
        co_await sleepCoro(loop, 0.025);
    }

    // Leader path: execute downstream exactly once. (co_await is
    // not permitted inside a catch handler, so the failure cleanup
    // runs after the handler, before rethrowing.)
    HttpResponsePtr resp;
    std::exception_ptr leaderError;
    try
    {
        resp = co_await next;
    }
    catch (...)
    {
        leaderError = std::current_exception();
    }
    if (leaderError)
    {
        if (client)
        {
            try
            {
                (void)co_await client->execCommandCoro(Deadline::none(),
                                                       "DEL %s",
                                                       redisKey.c_str());
            }
            catch (...)
            {
            }
        }
        memoryRelease(store, scope);
        std::rethrow_exception(leaderError);
    }
    const bool cacheable =
        resp && static_cast<int>(resp->statusCode()) < 500 &&
        resp->getBody().size() <= cfg->maxStoredBodyBytes;
    if (cacheable)
    {
        auto record = captureRecord(resp, fingerprint);
        if (client)
        {
            try
            {
                const std::string doneJson =
                    redisRecordToJson(fingerprint, &record);
                const std::string ttlSeconds = std::to_string(
                    (std::max)(int64_t{1}, (int64_t)cfg->ttl.count()));
                (void)co_await client->execCommandCoro(
                    Deadline::none(),
                    "SET %s %s EX %s",
                    redisKey.c_str(),
                    doneJson.c_str(),
                    ttlSeconds.c_str());
                memoryRelease(store, scope);
                co_return resp;
            }
            catch (const std::exception &e)
            {
                LOG_ERROR << "IdempotencyFilter: redis SET failed ("
                          << e.what() << "); storing in memory";
                client = nullptr;
            }
        }
        memoryStoreCompleted(store, scope, std::move(record));
    }
    else
    {
        if (client)
        {
            try
            {
                (void)co_await client->execCommandCoro(Deadline::none(),
                                                       "DEL %s",
                                                       redisKey.c_str());
            }
            catch (...)
            {
            }
        }
        memoryRelease(store, scope);
    }
    co_return resp;
}

#else

void IdempotencyFilter::invoke(const HttpRequestPtr &req,
                               MiddlewareNextCallback &&nextCb,
                               MiddlewareCallback &&mcb)
{
    (void)req;
    // Without coroutine support the capture/replay protocol cannot
    // be implemented safely; pass through untouched (documented
    // limitation of non-coroutine builds).
    nextCb(std::move(mcb));
}

#endif

namespace plugin
{
namespace
{

bool jsonBool(const JsonValue &cfg, const char *name, bool fallback)
{
    return cfg.isMember(name) && cfg[name].isBool() ? cfg[name].asBool()
                                                    : fallback;
}
std::optional<std::string> jsonString(const JsonValue &cfg,
                                      const char *name)
{
    if (cfg.isMember(name) && cfg[name].isString())
        return cfg[name].asString();
    return std::nullopt;
}
std::optional<int64_t> jsonInt(const JsonValue &cfg, const char *name)
{
    if (cfg.isMember(name) && cfg[name].isNumeric())
        return cfg[name].asInt64();
    return std::nullopt;
}

}  // namespace

void Idempotency::initAndStart(const JsonValue &config)
{
    const JsonValue emptyObject(JsonValue::Type::Object);
    const JsonValue &cfg = config.isObject() ? config : emptyObject;
    IdempotencyFilter::Config filterConfig;
    filterConfig.enabled = jsonBool(cfg, "enabled", true);
    if (auto value = jsonString(cfg, "header_name"))
        filterConfig.headerName = *value;
    if (auto value = jsonInt(cfg, "ttl_seconds"))
        filterConfig.ttl = std::chrono::seconds{(std::max)(int64_t{1}, *value)};
    if (auto value = jsonInt(cfg, "max_entries"))
    {
        if (*value > 0)
            filterConfig.maxEntries = static_cast<std::size_t>(*value);
    }
    if (auto value = jsonInt(cfg, "max_stored_body_bytes"))
    {
        if (*value >= 0)
            filterConfig.maxStoredBodyBytes =
                static_cast<std::size_t>(*value);
    }
    if (auto value = jsonInt(cfg, "inflight_wait_timeout_ms"))
    {
        if (*value >= 0)
            filterConfig.inFlightWaitTimeout =
                std::chrono::milliseconds{*value};
    }
    if (auto value = jsonString(cfg, "redis_client"))
        filterConfig.redisClientName = *value;
    IdempotencyFilter::setConfig(std::move(filterConfig));
}

}  // namespace plugin
}  // namespace drogon
