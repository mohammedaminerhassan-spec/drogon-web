#include <drogon/plugins/HeaderPropagator.h>

#include <drogon/HttpAppFramework.h>
#include <drogon/plugins/Tracing.h>
#include <drogon/utils/Utilities.h>
#include <ultrantor/utils/Logger.h>
#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace
{
using drogon::JsonValue;
constexpr std::size_t kMaxPropagatedHeaders = 64;
constexpr std::size_t kMaxPropagatedValueSize = 4096;

// Captured headers live behind a shared pointer so the thread-local
// current set and the per-request attribute snapshot can share one
// immutable map instead of copying it per hop.
thread_local std::shared_ptr<const drogon::utils::PropagatedHeaders>
    currentHeadersPtr;
thread_local uint64_t currentGeneration{0};
thread_local bool hasCurrentHeaders{false};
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
const std::string &propagatedGenerationAttributeKey()
{
    static const std::string key =
        std::string(
            drogon::plugin::HeaderPropagator::propagatedHeadersAttributeKey()) +
        ".generation";
    return key;
}
void clearMatchedCurrentHeaders(const drogon::HttpRequestPtr &req)
{
    if (!req)
        return;
    auto attrs = req->attributes();
    if (!attrs)
        return;
    const std::string &key = propagatedGenerationAttributeKey();
    if (!attrs->find(key))
        return;
    const uint64_t generation = attrs->get<uint64_t>(key);
    drogon::utils::clearCurrentPropagatedHeadersIfGeneration(generation);
}

bool readBool(const JsonValue &config,
              const char *key,
              bool fallback,
              const char *pluginName)
{
    const JsonValue *value = config.find(key);
    if (value == nullptr)
        return fallback;
    if (!value->isBool())
    {
        LOG_ERROR << pluginName << ": config '" << key
                  << "' must be a boolean, using "
                  << (fallback ? "true" : "false");
        return fallback;
    }
    return value->asBool();
}
std::vector<std::string> readStringList(const JsonValue &config,
                                        const char *key,
                                        const char *pluginName)
{
    std::vector<std::string> out;
    const JsonValue *found = config.find(key);
    if (found == nullptr)
        return out;
    const auto &value = *found;
    if (value.isString())
    {
        const std::string_view text = value.asStringView();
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
            drogon::utils::trim(element.asStringView());
        if (!trimmed.empty())
            out.push_back(std::string(trimmed));
    }
    return out;
}

bool isFramingHeader(const std::string &lowerName)
{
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
}

namespace drogon
{
namespace utils
{

const PropagatedHeaders *getCurrentPropagatedHeaders()
{
    return hasCurrentHeaders && currentHeadersPtr ? currentHeadersPtr.get()
                                                  : nullptr;
}

uint64_t adoptCurrentPropagatedHeaders(
    std::shared_ptr<const PropagatedHeaders> headers)
{
    if (!headers || headers->empty())
    {
        clearCurrentPropagatedHeaders();
        return 0;
    }
    uint64_t generation = ++nextGeneration;
    if (generation == 0)
        generation = ++nextGeneration;
    currentHeadersPtr = std::move(headers);
    currentGeneration = generation;
    hasCurrentHeaders = true;
    return generation;
}

uint64_t setCurrentPropagatedHeaders(const PropagatedHeaders &headers)
{
    auto filtered = filterHeaders(headers);
    if (filtered.empty())
    {
        clearCurrentPropagatedHeaders();
        return 0;
    }
    return adoptCurrentPropagatedHeaders(
        std::make_shared<const PropagatedHeaders>(std::move(filtered)));
}

void clearCurrentPropagatedHeaders()
{
    currentHeadersPtr.reset();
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
        if (req->getHeader(entry.first).empty())
            req->addHeader(entry.first, entry.second);
    }
}

std::optional<Deadline> currentDeadline()
{
    const auto *current = getCurrentPropagatedHeaders();
    if (!current)
        return std::nullopt;
    const auto key = std::string(Deadline::kHeaderName);
    const auto it = current->find(key);
    if (it == current->end())
        return std::nullopt;
    return Deadline::fromHeaderValue(it->second);
}

std::optional<Deadline> deadlineFromRequest(const HttpRequestPtr &req)
{
    if (!req)
        return std::nullopt;
    return Deadline::fromHeaderValue(
        req->getHeader(std::string(Deadline::kHeaderName)));
}

}

namespace plugin
{

std::optional<Deadline> HeaderPropagator::deadlineFromRequest(
    const HttpRequestPtr &req)
{
    return utils::deadlineFromRequest(req);
}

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
    const auto shared =
        attrs->get<std::shared_ptr<const utils::PropagatedHeaders>>(key);
    return shared ? *shared : utils::PropagatedHeaders{};
}

void HeaderPropagator::onRequest(const HttpRequestPtr &req)
{
    utils::clearCurrentPropagatedHeaders();
    if (!req)
        return;
    // Capture directly into the final map: headerNames_ were
    // trimmed and lowercased at init, and values are trimmed and
    // validated below, so no second filtering pass is needed.
    utils::PropagatedHeaders captured;
    for (const auto &name : headerNames_)
    {
        if (captured.size() >= kMaxPropagatedHeaders)
            break;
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
    if (propagateTraceContext_)
    {
        const auto &rawTraceparent = req->getHeader("traceparent");
        if (!rawTraceparent.empty())
        {
            drogon::utils::TraceContext traceContext;
            if (drogon::utils::parseTraceparent(rawTraceparent,
                                                traceContext))
            {
                captured["traceparent"] =
                    drogon::utils::formatTraceparent(traceContext);
                const auto &rawTracestate = req->getHeader("tracestate");
                if (!rawTracestate.empty() &&
                    rawTracestate.size() <= kMaxPropagatedValueSize &&
                    !containsForbiddenCtl(rawTracestate))
                {
                    captured["tracestate"] =
                        std::string(drogon::utils::trim(
                            std::string_view(rawTracestate)));
                }
            }
            else
            {
                LOG_WARN << "HeaderPropagator: dropping malformed "
                            "traceparent header";
            }
        }
    }
    if (propagateDeadline_)
    {
        const auto deadlineKey = std::string(Deadline::kHeaderName);
        const auto &raw = req->getHeader(deadlineKey);
        if (!raw.empty())
        {
            if (const auto parsed = Deadline::fromHeaderValue(raw))
            {
                captured[deadlineKey] = parsed->toHeaderValue();
            }
            else
            {
                LOG_WARN << "HeaderPropagator: dropping malformed "
                            "deadline header '"
                         << deadlineKey << "'";
            }
        }
    }
    if (captured.empty())
        return;
    auto shared = std::make_shared<const utils::PropagatedHeaders>(
        std::move(captured));
    const uint64_t generation =
        utils::adoptCurrentPropagatedHeaders(shared);
    if (generation == 0)
        return;
    if (auto attrs = req->attributes())
    {
        // Share the same immutable map with the request snapshot
        // (refcount copy only); the generation travels in its own
        // attribute for matched clearing.
        attrs->insert(propagatedHeadersAttributeKey(), std::move(shared));
        attrs->insert(propagatedGenerationAttributeKey(), generation);
    }
}

void HeaderPropagator::onPreSending(const HttpRequestPtr &req)
{
    clearMatchedCurrentHeaders(req);
}

void HeaderPropagator::initAndStart(const JsonValue &config)
{
    const JsonValue emptyObject(JsonValue::Type::Object);
    const JsonValue &cfg = config.isObject() ? config : emptyObject;
    if (!config.isNull() && !config.isObject())
    {
        LOG_ERROR << "HeaderPropagator: plugin config must be an "
                     "object, using defaults";
    }
    enabled_ = readBool(cfg, "enabled", true, "HeaderPropagator");
    propagateDeadline_ =
        readBool(cfg, "propagate_deadline", true, "HeaderPropagator");
    propagateTraceContext_ =
        readBool(cfg, "propagate_trace_context", true, "HeaderPropagator");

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
            continue;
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
    if (headerNames_.empty() && !propagateDeadline_ &&
        !propagateTraceContext_)
    {
        LOG_WARN << "HeaderPropagator: no valid header names "
                    "configured and deadline/trace-context "
                    "propagation are disabled; plugin is inert";
        return;
    }

    std::weak_ptr<HeaderPropagator> weakPtr = shared_from_this();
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
              << " header name(s), deadline propagation "
              << (propagateDeadline_ ? "enabled" : "disabled")
              << ", trace-context propagation "
              << (propagateTraceContext_ ? "enabled" : "disabled");
}

void HeaderPropagator::shutdown()
{
    LOG_TRACE << "HeaderPropagator plugin is shutdown!";
}

}
}
