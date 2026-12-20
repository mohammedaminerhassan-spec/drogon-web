#include <drogon/plugins/JwtAuth.h>
#include <drogon/security/SecureString.h>
#include <drogon/utils/Utilities.h>
#include <ultrantor/net/EventLoop.h>
#include <ultrantor/utils/ConcurrentTaskQueue.h>
#include <ultrantor/utils/Logger.h>
#include <any>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace drogon
{
namespace
{

#if defined(__cpp_lib_atomic_shared_ptr) && \
    __cpp_lib_atomic_shared_ptr >= 201711L
std::atomic<std::shared_ptr<const JwtAuthFilter::Config>>
    &jwtAuthConfigSlot()
{
    static std::atomic<std::shared_ptr<const JwtAuthFilter::Config>> slot;
    return slot;
}
#else
std::mutex &jwtAuthConfigMutex()
{
    static std::mutex mutex;
    return mutex;
}

std::shared_ptr<const JwtAuthFilter::Config> &jwtAuthConfigSlot()
{
    static std::shared_ptr<const JwtAuthFilter::Config> slot;
    return slot;
}
#endif

HttpResponsePtr makeTextResponse(HttpStatusCode code, const char *body)
{
    auto resp = HttpResponse::newHttpResponse(code, CT_TEXT_PLAIN);
    resp->setBody(body);
    return resp;
}

std::optional<std::string_view> bearerToken(std::string_view header)
{
    const std::size_t sep = header.find_first_of(" \t");
    if (sep == std::string_view::npos)
        return std::nullopt;
    if (!drogon::utils::ci_equals(header.substr(0, sep), "Bearer"))
        return std::nullopt;
    std::string_view token = header.substr(sep + 1);
    drogon::utils::trim_inplace(token);
    if (token.empty() ||
        token.find_first_of(" \t") != std::string_view::npos)
        return std::nullopt;
    return token;
}

std::optional<security::JwtAlgorithm> peekJwtAlgorithm(
    std::string_view token) noexcept
{
    try
    {
        const std::size_t dot = token.find('.');
        if (dot == std::string_view::npos || dot == 0)
            return std::nullopt;
        const auto headerJson =
            security::base64UrlDecodeStrict(token.substr(0, dot));
        if (!headerJson)
            return std::nullopt;
        JsonValue header;
        std::string parseError;
        if (!JsonValue::tryParse(*headerJson, header, &parseError) ||
            !header.isObject() || !header.isMember("alg") ||
            !header["alg"].isString())
            return std::nullopt;
        return security::jwtAlgorithmFromString(header["alg"].asString());
    }
    catch (...)
    {
        return std::nullopt;
    }
}

ultrantor::ConcurrentTaskQueue &jwtVerifyQueue()
{
    static ultrantor::ConcurrentTaskQueue *queue = []() {
        unsigned hc = std::thread::hardware_concurrency();
        std::size_t workers = 4;
        if (hc != 0)
        {
            workers = hc / 2;
            if (workers < 2)
                workers = 2;
            if (workers > 8)
                workers = 8;
        }
        return new ultrantor::ConcurrentTaskQueue(workers, "jwt-verify");
    }();
    return *queue;
}

constexpr std::size_t kMaxInFlightJwtVerify = 4096;

std::atomic<std::size_t> &jwtVerifyInFlight()
{
    static std::atomic<std::size_t> count{0};
    return count;
}

// Set during plugin shutdown so no new verification tasks are offloaded to
// the worker queue; the shutdown path then drains jwtVerifyInFlight() to
// zero. Seq-cst ordering on this flag together with the in-flight counter
// guarantees that, once shutdown observes zero in-flight tasks, no worker
// can still call loop->queueInLoop() afterwards.
std::atomic<bool> &jwtVerifyOffloadDisabled()
{
    static std::atomic<bool> flag{false};
    return flag;
}

void finishVerified(const HttpRequestPtr &req,
                    security::JwtVerifyResult &&verified,
                    FilterCallback &fcb,
                    FilterChainCallback &fccb)
{
    if (!verified)
    {
        LOG_WARN << "JwtAuthFilter: rejected token (" << verified.error
                 << ")";
        auto resp = makeTextResponse(k401Unauthorized, "Unauthorized");
        resp->addHeader("WWW-Authenticate",
                        "Bearer error=\"invalid_token\"");
        fcb(std::move(resp));
        return;
    }
    auto attributes = req->attributes();
    if (attributes)
    {
        attributes->insert(std::string(kJwtClaimsAttribute),
                           std::any(verified.claims));
        attributes->insert(std::string(kJwtHeaderAttribute),
                           std::any(verified.header));
        std::optional<std::string> subject;
        if (verified.claims.isObject() &&
            verified.claims.isMember("sub") &&
            verified.claims["sub"].isString())
        {
            subject = verified.claims["sub"].asString();
        }
        if (subject)
        {
            attributes->insert(std::string(kJwtSubjectAttribute),
                               std::any(std::move(*subject)));
        }
    }
    fccb();
}

std::optional<std::string> jsonString(const JsonValue &object,
                                      const char *name)
{
    if (!object.isObject() || !object.isMember(name))
        return std::nullopt;
    const JsonValue &value = object[name];
    if (!value.isString())
        return std::nullopt;
    return value.asString();
}

std::optional<std::string> readKeyFile(const std::string &path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return std::nullopt;
    std::string content((std::istreambuf_iterator<char>(in)),
                        std::istreambuf_iterator<char>());
    if (content.size() > 1024 * 1024)
        return std::nullopt;
    return content;
}

struct KeyEntry
{
    std::optional<std::string> kid;
    security::JwtKey key;
};

std::optional<security::JwtKey> keyFromConfigObject(const JsonValue &object)
{
    std::optional<std::string> algText = jsonString(object, "alg");
    if (!algText)
        algText = jsonString(object, "algorithm");
    std::optional<security::JwtAlgorithm> algorithm;
    if (algText)
    {
        algorithm = security::jwtAlgorithmFromString(*algText);
        if (!algorithm)
        {
            LOG_ERROR << "JwtAuth plugin: unsupported alg '" << *algText
                      << "' in key config";
            return std::nullopt;
        }
    }
    if (object.isMember("secret_env"))
    {
        std::optional<std::string> envName =
            jsonString(object, "secret_env");
        if (!envName || (algorithm &&
                         *algorithm != security::JwtAlgorithm::HS256))
        {
            LOG_ERROR << "JwtAuth plugin: invalid HS256 secret_env config";
            return std::nullopt;
        }
        const char *secret = std::getenv(envName->c_str());
        if (secret == nullptr || secret[0] == '\0')
        {
            LOG_ERROR << "JwtAuth plugin: environment variable '"
                      << *envName << "' is not set";
            return std::nullopt;
        }
        return security::JwtKey::symmetricSecret(secret);
    }
    if (object.isMember("secret"))
    {
        std::optional<std::string> secret = jsonString(object, "secret");
        if (!secret || (algorithm &&
                        *algorithm != security::JwtAlgorithm::HS256))
        {
            LOG_ERROR << "JwtAuth plugin: invalid HS256 secret config";
            return std::nullopt;
        }
        LOG_WARN << "JwtAuth plugin: literal HS256 secret in config is "
                    "discouraged; use secret_env instead";
        security::JwtKey result =
            security::JwtKey::symmetricSecret(*secret);
        security::wipeStdString(*secret);
        return result;
    }
    std::optional<std::string> pem = jsonString(object, "public_key_pem");
    if (!pem && object.isMember("public_key_path"))
    {
        std::optional<std::string> path =
            jsonString(object, "public_key_path");
        if (!path)
            return std::nullopt;
        pem = readKeyFile(*path);
        if (!pem)
        {
            LOG_ERROR << "JwtAuth plugin: failed to read public key file '"
                      << *path << "'";
            return std::nullopt;
        }
    }
    if (pem)
    {
        const security::JwtAlgorithm alg =
            algorithm.value_or(security::JwtAlgorithm::RS256);
        if (alg == security::JwtAlgorithm::HS256)
        {
            LOG_ERROR << "JwtAuth plugin: HS256 requires a secret, not a "
                         "public key";
            return std::nullopt;
        }
        return security::JwtKey::fromPemPublic(alg, *pem);
    }
    LOG_ERROR << "JwtAuth plugin: key config has no secret_env, secret, "
                 "public_key_pem or public_key_path";
    return std::nullopt;
}

security::JwtKeyResolver resolverForEntries(std::vector<KeyEntry> entries)
{
    std::shared_ptr<std::vector<KeyEntry>> owned(
        new std::vector<KeyEntry>(std::move(entries)),
        [](std::vector<KeyEntry> *ownedEntries) {
            if (ownedEntries != nullptr)
            {
                for (auto &entry : *ownedEntries)
                {
                    security::wipeJwtKeyMaterial(entry.key);
                }
                delete ownedEntries;
            }
        });
    const std::shared_ptr<const std::vector<KeyEntry>> captured(
        std::move(owned));
    return [captured](std::string_view kid,
                      security::JwtAlgorithm algorithm)
           -> std::optional<security::JwtKey> {
        if (!kid.empty())
        {
            for (const KeyEntry &entry : *captured)
            {
                if (entry.key.algorithm == algorithm && entry.kid &&
                    *entry.kid == kid)
                    return entry.key;
            }
            return std::nullopt;
        }
        std::optional<security::JwtKey> wildcard;
        std::size_t candidates = 0;
        for (const KeyEntry &entry : *captured)
        {
            if (entry.key.algorithm != algorithm)
                continue;
            ++candidates;
            if (!entry.kid && !wildcard)
                wildcard = entry.key;
        }
        if (candidates == 1)
        {
            for (const KeyEntry &entry : *captured)
            {
                if (entry.key.algorithm == algorithm)
                    return entry.key;
            }
        }
        return wildcard;
    };
}

}
void JwtAuthFilter::setConfig(Config config)
{
#if defined(__cpp_lib_atomic_shared_ptr) && \
    __cpp_lib_atomic_shared_ptr >= 201711L
    jwtAuthConfigSlot().store(
        std::make_shared<const Config>(std::move(config)));
#else
    std::lock_guard<std::mutex> lock(jwtAuthConfigMutex());
    jwtAuthConfigSlot() =
        std::make_shared<const Config>(std::move(config));
#endif
}

JwtAuthFilter::Config JwtAuthFilter::config()
{
    auto snapshot = configSnapshot();
    if (!snapshot)
        return Config{};
    return *snapshot;
}

std::shared_ptr<const JwtAuthFilter::Config>
JwtAuthFilter::configSnapshot()
{
#if defined(__cpp_lib_atomic_shared_ptr) && \
    __cpp_lib_atomic_shared_ptr >= 201711L
    return jwtAuthConfigSlot().load();
#else
    std::lock_guard<std::mutex> lock(jwtAuthConfigMutex());
    return jwtAuthConfigSlot();
#endif
}

void JwtAuthFilter::doFilter(const HttpRequestPtr &req,
                             FilterCallback &&fcb,
                             FilterChainCallback &&fccb)
{
    auto cfg = configSnapshot();
    if (!cfg)
    {
        LOG_ERROR << "JwtAuthFilter: no configuration set, rejecting "
                     "request";
        fcb(makeTextResponse(k401Unauthorized, "Unauthorized"));
        return;
    }
    for (const std::string &prefix : cfg->exemptPathPrefixes)
    {
        if (prefix.empty())
            continue;
        const std::string &path = req->path();
        if (path.size() < prefix.size() ||
            path.compare(0, prefix.size(), prefix) != 0)
        {
            continue;
        }
        const bool boundary = path.size() == prefix.size() ||
                              prefix.back() == '/' ||
                              path[prefix.size()] == '/';
        if (boundary)
        {
            fccb();
            return;
        }
    }
    auto token = bearerToken(req->getHeader("Authorization"));
    if (!token)
    {
        fcb(makeTextResponse(k401Unauthorized, "Unauthorized"));
        return;
    }
    const auto peekedAlg = peekJwtAlgorithm(*token);
    ultrantor::EventLoop *loop =
        ultrantor::EventLoop::getEventLoopOfCurrentThread();
    const bool offload = peekedAlg &&
                         *peekedAlg != security::JwtAlgorithm::HS256 &&
                         cfg->expected.allowedAlgorithms.count(*peekedAlg) !=
                             0 &&
                         loop != nullptr &&
                         !jwtVerifyOffloadDisabled().load(
                             std::memory_order_seq_cst);
    if (!offload)
    {
        security::JwtVerifyResult verified = security::decodeAndVerify(
            *token, cfg->keyResolver, cfg->expected);
        finishVerified(req, std::move(verified), fcb, fccb);
        return;
    }
    // Seq-cst: pairs with the shutdown drain's flag store + counter load so
    // a task submitted before shutdown is always counted before the drain
    // can observe zero.
    const std::size_t claimed =
        jwtVerifyInFlight().fetch_add(1, std::memory_order_seq_cst) + 1;
    if (claimed > kMaxInFlightJwtVerify)
    {
        jwtVerifyInFlight().fetch_sub(1, std::memory_order_relaxed);
        fcb(makeTextResponse(k503ServiceUnavailable,
                             "Service Unavailable"));
        return;
    }
    auto fcbPtr = std::make_shared<FilterCallback>(std::move(fcb));
    auto fccbPtr =
        std::make_shared<FilterChainCallback>(std::move(fccb));
    const std::string tokenText(*token);
    jwtVerifyQueue().runTaskInQueue(
        [loop, req, cfg, tokenText, fcbPtr, fccbPtr]() mutable {
            struct InFlightRelease
            {
                ~InFlightRelease()
                {
                    jwtVerifyInFlight().fetch_sub(1,
                                                  std::memory_order_relaxed);
                }
            } inFlightRelease;
            security::JwtVerifyResult verified =
                security::decodeAndVerify(tokenText, cfg->keyResolver,
                                          cfg->expected);
            loop->queueInLoop(
                [req, verified = std::move(verified), fcbPtr, fccbPtr]() mutable {
                    finishVerified(req, std::move(verified), *fcbPtr,
                                   *fccbPtr);
                });
        });
}

namespace plugin
{

void JwtAuth::initAndStart(const JsonValue &config)
{
    // Restart-safe: re-enable offloading (a previous shutdown disabled it).
    jwtVerifyOffloadDisabled().store(false, std::memory_order_seq_cst);
    const JsonValue emptyObject(JsonValue::Type::Object);
    const JsonValue &cfg = config.isObject() ? config : emptyObject;
    JwtAuthFilter::Config filterConfig;
    if (std::optional<std::string> issuer = jsonString(cfg, "issuer"))
        filterConfig.expected.issuer = *issuer;
    if (std::optional<std::string> audience =
            jsonString(cfg, "audience"))
        filterConfig.expected.audience = *audience;
    if (cfg.isMember("clock_skew_seconds") &&
        cfg["clock_skew_seconds"].isNumeric())
        filterConfig.expected.clockSkewSeconds =
            cfg["clock_skew_seconds"].asInt64();
    if (cfg.isMember("require_expiration") &&
        cfg["require_expiration"].isBool())
        filterConfig.expected.requireExpiration =
            cfg["require_expiration"].asBool();
    if (cfg.isMember("algorithms") && cfg["algorithms"].isArray())
    {
        std::set<security::JwtAlgorithm> allowed;
        for (const JsonValue &value : cfg["algorithms"])
        {
            if (!value.isString())
                continue;
            std::optional<security::JwtAlgorithm> algorithm =
                security::jwtAlgorithmFromString(value.asString());
            if (algorithm)
                allowed.insert(*algorithm);
            else
                LOG_ERROR << "JwtAuth plugin: unsupported alg '"
                          << value.asString() << "'";
        }
        if (allowed.empty())
        {
            // An explicitly configured 'algorithms' list that yields no
            // supported algorithm must not fall back to the permissive
            // default; reject every token instead (fail closed).
            LOG_ERROR << "JwtAuth plugin: 'algorithms' yielded no supported "
                         "algorithms; all tokens will be rejected";
            filterConfig.expected.allowedAlgorithms.clear();
        }
        else
        {
            filterConfig.expected.allowedAlgorithms = allowed;
        }
    }
    if (cfg.isMember("exempt_path_prefixes") &&
        cfg["exempt_path_prefixes"].isArray())
    {
        for (const JsonValue &value : cfg["exempt_path_prefixes"])
        {
            if (!value.isString())
                continue;
            const std::string prefix = value.asString();
            if (prefix.empty())
            {
                LOG_WARN << "JwtAuth plugin: ignoring empty "
                            "exempt_path_prefixes entry (an empty "
                            "prefix would exempt every path)";
                continue;
            }
            filterConfig.exemptPathPrefixes.push_back(prefix);
        }
    }
    std::vector<KeyEntry> entries;
    if (cfg.isMember("keys") && cfg["keys"].isArray())
    {
        for (const JsonValue &keyObject : cfg["keys"])
        {
            if (!keyObject.isObject())
                continue;
            std::optional<security::JwtKey> key =
                keyFromConfigObject(keyObject);
            if (!key)
                continue;
            KeyEntry entry;
            entry.kid = jsonString(keyObject, "kid");
            entry.key = std::move(*key);
            entries.push_back(std::move(entry));
        }
    }
    if (cfg.isMember("hs256_secret_env"))
    {
        JsonValue shortcut(JsonValue::Type::Object);
        shortcut["secret_env"] = cfg["hs256_secret_env"];
        if (std::optional<security::JwtKey> key =
                keyFromConfigObject(shortcut))
        {
            KeyEntry entry;
            entry.key = std::move(*key);
            entries.push_back(std::move(entry));
        }
    }
    if (cfg.isMember("public_key_pem") || cfg.isMember("public_key_path"))
    {
        std::optional<security::JwtKey> key = keyFromConfigObject(cfg);
        if (key)
        {
            KeyEntry entry;
            entry.kid = jsonString(cfg, "kid");
            entry.key = std::move(*key);
            entries.push_back(std::move(entry));
        }
    }
    if (entries.empty())
    {
        LOG_ERROR << "JwtAuth plugin: no usable keys configured; "
                     "JwtAuthFilter will reject every token";
    }
    filterConfig.keyResolver = resolverForEntries(std::move(entries));
    JwtAuthFilter::setConfig(std::move(filterConfig));
    security::clearJwtEvpKeyCache();
    LOG_TRACE << "JwtAuth plugin configured";
}

void JwtAuth::shutdown()
{
    // Stop offloading new verifications, then drain the tasks already in
    // flight so that no worker thread can call loop->queueInLoop() after
    // this point (the originating event loop may be destroyed during app
    // shutdown). Bounded wait: worst case we log and proceed.
    jwtVerifyOffloadDisabled().store(true, std::memory_order_seq_cst);
    for (int i = 0; i < 200 &&
              jwtVerifyInFlight().load(std::memory_order_seq_cst) > 0;
         ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (jwtVerifyInFlight().load(std::memory_order_seq_cst) > 0)
    {
        LOG_WARN << "JwtAuth plugin: timed out waiting for in-flight JWT "
                    "verifications to drain";
    }
    LOG_TRACE << "JwtAuth plugin is shutdown!";
}

}
}
