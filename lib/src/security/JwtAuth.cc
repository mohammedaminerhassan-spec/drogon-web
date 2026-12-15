#include <drogon/plugins/JwtAuth.h>
#include <drogon/security/SecureString.h>
#include <drogon/utils/Utilities.h>
#include <ultrantor/net/EventLoop.h>
#include <ultrantor/utils/ConcurrentTaskQueue.h>
#include <ultrantor/utils/Logger.h>
#include <any>
#include <atomic>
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

// Reads only the unverified header alg, to decide whether the
// expensive asymmetric verification should be offloaded. Failure
// maps to the inline path, which produces the authoritative error.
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

// Process-wide worker queue for asymmetric JWT verification,
// intentionally leaked: filter instances are framework-owned and
// may come and go, while queued verifications must never outlive a
// queue they were submitted to. Threads are reclaimed by the OS at
// process exit (same pattern as the NoSQL BoundedExecutor).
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

// Shared tail of doFilter: runs on the request loop thread in both
// the inline and offloaded paths (resumed via queueInLoop after
// off-loop verification), so response creation, request attribute
// insertion, logging, and chain continuation keep their original
// thread affinity.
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
    // The captured entries are wiped when the last reference dies,
    // which is after every in-flight filter call holding this
    // resolver has finished. Wiping in place at reload time instead
    // would race with concurrent verifications reading the entries.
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
        const std::string &path = req->path();
        if (path.size() < prefix.size() ||
            path.compare(0, prefix.size(), prefix) != 0)
        {
            continue;
        }
        const bool boundary =
            path.size() == prefix.size() || prefix.empty() ||
            prefix.back() == '/' || path[prefix.size()] == '/';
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
    // Asymmetric verification (public-key crypto) runs off the IO
    // loop on the shared jwt-verify queue; HS256 (one HMAC) and any
    // token whose alg cannot be peeked or is not allowed stay
    // inline. The continuation callbacks are movable std::function
    // values (HttpFilterBase::invoke wraps them in shared state);
    // they are moved into the task and invoked only from
    // finishVerified on this loop thread via queueInLoop. The
    // request and configuration snapshot are held by shared_ptr in
    // the captures, so nothing here depends on filter-instance
    // lifetime. Off-loop verification uses only thread-safe inputs:
    // an immutable config snapshot, a copied token string, and
    // decodeAndVerify over local values (shared EVP_PKEY objects
    // are only read, as in the pre-existing global EVP cache).
    const auto peekedAlg = peekJwtAlgorithm(*token);
    ultrantor::EventLoop *loop =
        ultrantor::EventLoop::getEventLoopOfCurrentThread();
    const bool offload = peekedAlg &&
                         *peekedAlg != security::JwtAlgorithm::HS256 &&
                         cfg->expected.allowedAlgorithms.count(*peekedAlg) !=
                             0 &&
                         loop != nullptr;
    if (!offload)
    {
        security::JwtVerifyResult verified = security::decodeAndVerify(
            *token, cfg->keyResolver, cfg->expected);
        finishVerified(req, std::move(verified), fcb, fccb);
        return;
    }
    auto fcbPtr = std::make_shared<FilterCallback>(std::move(fcb));
    auto fccbPtr =
        std::make_shared<FilterChainCallback>(std::move(fccb));
    const std::string tokenText(*token);
    jwtVerifyQueue().runTaskInQueue(
        [loop, req, cfg, tokenText, fcbPtr, fccbPtr]() mutable {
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
        if (!allowed.empty())
            filterConfig.expected.allowedAlgorithms = allowed;
    }
    if (cfg.isMember("exempt_path_prefixes") &&
        cfg["exempt_path_prefixes"].isArray())
    {
        for (const JsonValue &value : cfg["exempt_path_prefixes"])
        {
            if (value.isString())
                filterConfig.exemptPathPrefixes.push_back(value.asString());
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
    // Reload boundary: drop parsed key material from the previous
    // configuration so revoked keys are released promptly. New
    // material is content-addressed in the cache and could not hit
    // a stale entry even without this clear.
    security::clearJwtEvpKeyCache();
    LOG_TRACE << "JwtAuth plugin configured";
}

void JwtAuth::shutdown()
{
    LOG_TRACE << "JwtAuth plugin is shutdown!";
}

}
}
