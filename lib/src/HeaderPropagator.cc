#include <drogon/plugins/HeaderPropagator.h>

#include <drogon/HttpAppFramework.h>
#include <drogon/utils/Utilities.h>
#include <trantor/utils/Logger.h>
#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace
{
// Shared capture limits, enforced both by the plugin capture
// path (with logging) and by utils::setCurrentPropagatedHeaders
// (silent filtering for manual callers).
constexpr std::size_t kMaxPropagatedHeaders = 64;
constexpr std::size_t kMaxPropagatedValueSize = 4096;

thread_local drogon::utils::PropagatedHeaders currentHeaders;
thread_local uint64_t currentGeneration{0};
thread_local bool hasCurrentHeaders{false};
// Pre-incremented on every store, so the first generation is 1
// and 0 stays reserved for "no context".
thread_local uint64_t nextGeneration{0};

bool isTokenChar(unsigned char c)
{
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9'))
    {
        return true;
    }
    switch (c)
    {
        case '!':
        case '#':
        case '$':
        case '%':
        case '&':
            return true;
        case '\'':
        case '*':
        case '+':
        case '-':
        case '.':
        case '^':
        case '_':
        case '`':
        case '|':
        case '~':
            return true;
        default:
            return false;
    }
}

bool isToken(std::string_view value)
{
    if (value.empty())
        return false;
    for (const char ch : value)
    {
        if (!isTokenChar(static_cast<unsigned char>(ch)))
            return false;
    }
    return true;
}

std::string toLowerString(std::string_view value)
{
    std::string out(value);
    std::transform(out.begin(),
                   out.end(),
                   out.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    return out;
}

// Any control character (tab included) or DEL rejects the value:
// propagated values are re-emitted on client requests, where a
// stray control could split headers.
bool containsForbiddenCtl(std::string_view value)
{
    for (const char ch : value)
    {
        const auto c = static_cast<unsigned char>(ch);
        if (c < 0x20 || c == 0x7f)
            return true;
    }
    return false;
}

// Normalizes and filters a caller-supplied map. Keys are trimmed
// and lowercased and must be tokens; values are trimmed, must be
// non-empty, within the size cap, and free of controls. Invalid
// entries are dropped. Later entries win on case-folded key
// collisions.
drogon::utils::PropagatedHeaders filterHeaders(
    const drogon::utils::PropagatedHeaders &input)
{
    drogon::utils::PropagatedHeaders out;
    for (const auto &entry : input)
    {
        if (out.size() >= kMaxPropagatedHeaders)
            break;
        const auto key = toLowerString(
            drogon::utils::trim(std::string_view(entry.first)));
        if (!isToken(key))
            continue;
        const auto value =
            drogon::utils::trim(std::string_view(entry.second));
        if (value.empty() || value.size() > kMaxPropagatedValueSize ||
            containsForbiddenCtl(value))
        {
            continue;
        }
        out[key] = std::string(value);
    }
    return out;
}

// Clears the thread-local slot only when it still holds the
// snapshot stored for @p req. A response completing late for an
// earlier request must not clear a newer request context that
// this thread now carries.
void clearMatchedCurrentHeaders(const drogon::HttpRequestPtr &req)
{
    if (!req)
        return;
    auto attrs = req->attributes();
    if (!attrs)
        return;
    const std::string key =
        drogon::plugin::HeaderPropagator::propagatedHeadersAttributeKey();
    if (!attrs->find(key))
        return;
    const auto &snapshot =
        attrs->get<drogon::utils::PropagatedHeadersSnapshot>(key);
    drogon::utils::clearCurrentPropagatedHeadersIfGeneration(
        snapshot.generation);
}

bool readBool(const Json::Value &config,
              const char *key,
              bool fallback,
              const char *pluginName)
{
    if (!config.isMember(key))
        return fallback;
    const auto &value = config[key];
    if (!value.isBool())
    {
        LOG_ERROR << pluginName << ": config '" << key
                  << "' must be a boolean, using "
                  << (fallback ? "true" : "false");
        return fallback;
    }
    return value.asBool();
}

// Accepts a single string (split on commas, entries trimmed) or
// an array of strings (entries trimmed). Anything else, and
// non-string array entries, are logged and skipped.
std::vector<std::string> readStringList(const Json::Value &config,
                                        const char *key,
                                        const char *pluginName)
{
    std::vector<std::string> out;
    if (!config.isMember(key))
        return out;
    const auto &value = config[key];
    if (value.isString())
    {
        const auto text = value.asString();
        for (const auto token : drogon::utils::splitStringView(text, ","))
        {
            if (!token.empty())
                out.push_back(std::string(token));
        }
        return out;
    }
    if (!value.isArray())
    {
        LOG_ERROR << pluginName << ": config '" << key
                  << "' must be a string or an array of strings";
        return out;
    }
    for (const auto &element : value)
    {
        if (!element.isString())
        {
            LOG_ERROR << pluginName << ": config '" << key
                      << "' entries must be strings, skipping entry";
            continue;
        }
        const auto trimmed =
            drogon::utils::trim(std::string_view(element.asString()));
        if (!trimmed.empty())
            out.push_back(std::string(trimmed));
    }
    return out;
}

bool isFramingHeader(const std::string &lowerName)
{
    // Propagating any of these would corrupt the outgoing
    // request head (host routing, body framing, or hop-by-hop
    // state), so they are refused regardless of configuration.
    static const std::vector<std::string> kFraming = {
        "host",
        "content-length",
        "content-encoding",
        "transfer-encoding",
        "connection",
        "te",
        "trailer",
        "upgrade"};
    return std::find(kFraming.begin(), kFraming.end(), lowerName) !=
           kFraming.end();
}

bool looksSensitive(const std::string &lowerName)
{
    static const std::vector<std::string> kFragments = {
        "auth", "cookie", "api-key", "apikey", "token", "secret"};
    for (const auto &fragment : kFragments)
    {
        if (lowerName.find(fragment) != std::string::npos)
            return true;
    }
    return false;
}
}  // namespace

namespace drogon
{
namespace utils
{

const PropagatedHeaders *getCurrentPropagatedHeaders()
{
    return hasCurrentHeaders ? &currentHeaders : nullptr;
}

uint64_t setCurrentPropagatedHeaders(const PropagatedHeaders &headers)
{
    auto filtered = filterHeaders(headers);
    if (filtered.empty())
    {
        clearCurrentPropagatedHeaders();
        return 0;
    }
    uint64_t generation = ++nextGeneration;
    if (generation == 0)
        generation = ++nextGeneration;  // wraparound guard
    currentHeaders = std::move(filtered);
    currentGeneration = generation;
    hasCurrentHeaders = true;
    return generation;
}

void clearCurrentPropagatedHeaders()
{
    currentHeaders.clear();
    currentGeneration = 0;
    hasCurrentHeaders = false;
}

bool clearCurrentPropagatedHeadersIfGeneration(uint64_t generation)
{
    if (!hasCurrentHeaders || generation == 0 ||
        generation != currentGeneration)
    {
        return false;
    }
    clearCurrentPropagatedHeaders();
    return true;
}

void injectPropagatedHeaders(const HttpRequestPtr &req)
{
    if (!req)
        return;
    const auto *current = getCurrentPropagatedHeaders();
    if (!current)
        return;
    for (const auto &entry : *current)
    {
        // A header the caller set explicitly always wins.
        if (req->getHeader(entry.first).empty())
            req->addHeader(entry.first, entry.second);
    }
}

}  // namespace utils

namespace plugin
{

utils::PropagatedHeaders HeaderPropagator::propagatedHeadersFromRequest(
    const HttpRequestPtr &req)
{
    if (!req)
        return utils::PropagatedHeaders{};
    auto attrs = req->attributes();
    if (!attrs)
        return utils::PropagatedHeaders{};
    const std::string key = propagatedHeadersAttributeKey();
    if (!attrs->find(key))
        return utils::PropagatedHeaders{};
    return attrs->get<utils::PropagatedHeadersSnapshot>(key).headers;
}

void HeaderPropagator::onRequest(const HttpRequestPtr &req)
{
    // Start from a clean slot: this observer is the first stage
    // for the request, and a stale context from the previous
    // request on this IO thread must never leak into it.
    utils::clearCurrentPropagatedHeaders();
    if (!req)
        return;
    utils::PropagatedHeaders captured;
    for (const auto &name : headerNames_)
    {
        const auto &raw = req->getHeader(name);
        if (raw.empty())
            continue;
        const auto value = drogon::utils::trim(std::string_view(raw));
        if (value.empty())
            continue;
        if (value.size() > kMaxPropagatedValueSize)
        {
            LOG_WARN << "HeaderPropagator: dropping oversized value "
                        "for header '"
                     << name << "' (" << value.size() << " bytes)";
            continue;
        }
        if (containsForbiddenCtl(value))
        {
            LOG_WARN << "HeaderPropagator: dropping header '" << name
                     << "' whose value contains a control character";
            continue;
        }
        captured[name] = std::string(value);
    }
    if (captured.empty())
        return;
    const uint64_t generation =
        utils::setCurrentPropagatedHeaders(captured);
    if (generation == 0)
        return;
    const auto *stored = utils::getCurrentPropagatedHeaders();
    if (!stored)
        return;
    if (auto attrs = req->attributes())
    {
        attrs->insert(propagatedHeadersAttributeKey(),
                      utils::PropagatedHeadersSnapshot{*stored,
                                                       generation});
    }
}

void HeaderPropagator::onPreSending(const HttpRequestPtr &req)
{
    clearMatchedCurrentHeaders(req);
}

void HeaderPropagator::initAndStart(const Json::Value &config)
{
    const Json::Value emptyObject(Json::objectValue);
    const Json::Value &cfg = config.isObject() ? config : emptyObject;
    if (!config.isNull() && !config.isObject())
    {
        LOG_ERROR << "HeaderPropagator: plugin config must be an "
                     "object, using defaults";
    }
    enabled_ = readBool(cfg, "enabled", true, "HeaderPropagator");

    headerNames_.clear();
    const auto entries = readStringList(cfg, "headers", "HeaderPropagator");
    for (const auto &entry : entries)
    {
        const auto name = toLowerString(entry);
        if (!isToken(name))
        {
            LOG_ERROR << "HeaderPropagator: header name '" << entry
                      << "' is not an HTTP token, skipping it";
            continue;
        }
        if (isFramingHeader(name))
        {
            LOG_ERROR << "HeaderPropagator: refusing to propagate "
                         "framing header '"
                      << name << "', skipping it";
            continue;
        }
        if (std::find(headerNames_.begin(), headerNames_.end(), name) !=
            headerNames_.end())
        {
            continue;  // duplicate after normalization
        }
        if (headerNames_.size() >= kMaxPropagatedHeaders)
        {
            LOG_ERROR << "HeaderPropagator: too many headers "
                         "configured (limit "
                      << kMaxPropagatedHeaders
                      << "), skipping '" << name << "'";
            continue;
        }
        if (looksSensitive(name))
        {
            LOG_WARN << "HeaderPropagator: header '" << name
                     << "' looks credential-bearing; it will be "
                        "forwarded to every downstream client "
                        "request while in context";
        }
        headerNames_.push_back(name);
    }

    if (!enabled_)
    {
        LOG_WARN << "HeaderPropagator: disabled by config "
                    "'enabled': false; no advice will be registered";
        return;
    }
    if (headerNames_.empty())
    {
        LOG_WARN << "HeaderPropagator: no valid header names "
                    "configured; plugin is inert";
        return;
    }

    std::weak_ptr<HeaderPropagator> weakPtr = shared_from_this();
    // Observer form: runs before routing on the accepting IO
    // thread for HTTP and WebSocket-upgrade requests, and cannot
    // short-circuit the chain (same stage as Tracing).
    drogon::app().registerPreRoutingAdvice(
        [weakPtr](const HttpRequestPtr &req) {
            auto thisPtr = weakPtr.lock();
            if (!thisPtr)
            {
                drogon::utils::clearCurrentPropagatedHeaders();
                return;
            }
            thisPtr->onRequest(req);
        });
    drogon::app().registerPreSendingAdvice(
        [weakPtr](const HttpRequestPtr &req,
                  const HttpResponsePtr &) {
            if (auto thisPtr = weakPtr.lock())
            {
                thisPtr->onPreSending(req);
            }
            else
            {
                clearMatchedCurrentHeaders(req);
            }
        });
    LOG_TRACE << "HeaderPropagator: propagating " << headerNames_.size()
              << " header name(s)";
}

void HeaderPropagator::shutdown()
{
    LOG_TRACE << "HeaderPropagator plugin is shutdown!";
}

}  // namespace plugin
}  // namespace drogon
