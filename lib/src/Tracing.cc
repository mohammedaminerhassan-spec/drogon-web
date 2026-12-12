#include <drogon/plugins/Tracing.h>

#include <drogon/HttpAppFramework.h>
#include <drogon/utils/Utilities.h>
#include <trantor/utils/Logger.h>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <utility>

namespace
{
// W3C tracestate SHOULD NOT exceed 512 bytes; larger values are
// dropped on ingress (the traceparent itself stays valid).
constexpr std::size_t kMaxTracestateSize = 512;
// Minimal baggage round: bounded verbatim storage; larger values
// are dropped on ingress rather than truncated mid-entry.
constexpr std::size_t kMaxBaggageSize = 1024;
constexpr int kRandomAttempts = 8;

thread_local drogon::utils::TraceContext currentTraceContext;
thread_local bool hasCurrentTraceContext{false};

bool allZero(const uint8_t *ptr, std::size_t len)
{
    for (std::size_t i = 0; i < len; ++i)
    {
        if (ptr[i] != 0)
            return false;
    }
    return true;
}

// CSPRNG bytes that are not all zero (all-zero ids are invalid).
// Returns false when the CSPRNG itself keeps failing; callers must
// drop propagation instead of falling back to a weak identifier.
bool randomNonZeroBytes(uint8_t *ptr, std::size_t len)
{
    for (int attempt = 0; attempt < kRandomAttempts; ++attempt)
    {
        if (drogon::utils::secureRandomBytes(ptr, len) &&
            !allZero(ptr, len))
        {
            return true;
        }
    }
    return false;
}

// Strict lowercase hex nibble; uppercase is rejected by design.
int hexNibble(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return 10 + (c - 'a');
    return -1;
}

bool decodeHex(std::string_view hex, uint8_t *out, std::size_t byteLen)
{
    if (hex.size() != 2 * byteLen)
        return false;
    for (std::size_t i = 0; i < byteLen; ++i)
    {
        const int hi = hexNibble(hex[2 * i]);
        const int lo = hexNibble(hex[2 * i + 1]);
        if (hi < 0 || lo < 0)
            return false;
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

void appendHex(const uint8_t *ptr, std::size_t len, std::string &out)
{
    static constexpr char kHex[] = "0123456789abcdef";
    for (std::size_t i = 0; i < len; ++i)
    {
        out += kHex[(ptr[i] >> 4) & 0xf];
        out += kHex[ptr[i] & 0xf];
    }
}

bool containsForbiddenCtl(std::string_view value)
{
    for (const char ch : value)
    {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte < 0x20 || byte == 0x7f)
            return true;
    }
    return false;
}

// Tracestate is kept verbatim; only the size cap and the control
// character ban are enforced (a control would also make
// HttpRequestImpl::appendToBuffer drop the whole request).
bool isUsableTracestate(std::string_view value)
{
    return !value.empty() && value.size() <= kMaxTracestateSize &&
           !containsForbiddenCtl(value);
}

// RFC 7230 token characters, required for baggage keys/properties.
bool isTokenChar(char c)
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
    for (const char c : value)
    {
        if (!isTokenChar(c))
            return false;
    }
    return true;
}

// Minimal W3C Baggage validation: a comma list of key=value members
// with optional ;property segments. The value is stored verbatim
// when valid; no per-entry mutation API is offered this round.
bool isUsableBaggage(std::string_view value)
{
    if (value.empty() || value.size() > kMaxBaggageSize ||
        containsForbiddenCtl(value))
    {
        return false;
    }
    std::size_t start = 0;
    while (start <= value.size())
    {
        const std::size_t comma = value.find(',', start);
        const std::size_t end =
            comma == std::string_view::npos ? value.size() : comma;
        auto member = drogon::utils::trim(value.substr(start, end - start));
        if (member.empty())
            return false;
        const std::size_t eq = member.find('=');
        if (eq == std::string_view::npos)
            return false;
        if (!isToken(drogon::utils::trim(member.substr(0, eq))))
            return false;
        auto rest = member.substr(eq + 1);
        const std::size_t semi = rest.find(';');
        const auto entryValue = drogon::utils::trim(
            rest.substr(0, semi == std::string_view::npos ? rest.size()
                                                          : semi));
        for (const char ch : entryValue)
        {
            const auto byte = static_cast<unsigned char>(ch);
            // Visible ASCII except the structural characters.
            if (byte < 0x21 || byte > 0x7e || ch == '"' || ch == '\\')
                return false;
        }
        if (semi != std::string_view::npos)
        {
            auto props = rest.substr(semi + 1);
            std::size_t propStart = 0;
            while (propStart <= props.size())
            {
                const std::size_t propEnd = props.find(';', propStart);
                const auto prop = drogon::utils::trim(props.substr(
                    propStart,
                    propEnd == std::string_view::npos
                        ? props.size() - propStart
                        : propEnd - propStart));
                if (prop.empty())
                    return false;
                const std::size_t propEq = prop.find('=');
                if (propEq == std::string_view::npos)
                {
                    if (!isToken(prop))
                        return false;
                }
                else
                {
                    if (!isToken(
                            drogon::utils::trim(prop.substr(0, propEq))))
                        return false;
                    const auto propValue = drogon::utils::trim(
                        prop.substr(propEq + 1));
                    if (!propValue.empty() && !isToken(propValue))
                        return false;
                }
                if (propEnd == std::string_view::npos)
                    break;
                propStart = propEnd + 1;
            }
        }
        if (comma == std::string_view::npos)
            break;
        start = comma + 1;
    }
    return true;
}

// Clears the thread-local slot only when it still holds the
// context stored for @p req. A response completing late for an
// earlier request must not clear a newer request context that
// this thread now carries.
void clearMatchedCurrentContext(const drogon::HttpRequestPtr &req)
{
    if (!req)
        return;
    auto attrs = req->attributes();
    if (!attrs)
        return;
    const std::string key = drogon::plugin::Tracing::traceContextAttributeKey();
    if (!attrs->find(key))
        return;
    const auto &ctx = attrs->get<drogon::utils::TraceContext>(key);
    const auto *current = drogon::utils::getCurrentTraceContext();
    if (current && current->traceId == ctx.traceId &&
        current->spanId == ctx.spanId)
    {
        drogon::utils::clearCurrentTraceContext();
    }
}
}  // namespace

namespace drogon
{
namespace utils
{

bool TraceContext::isValid() const
{
    return !allZero(traceId.data(), traceId.size()) &&
           !allZero(spanId.data(), spanId.size());
}

bool parseTraceparent(std::string_view traceparent, TraceContext &out)
{
    out = TraceContext{};
    const auto value = trim(traceparent);
    // Version 00 layout: 2 + 1 + 32 + 1 + 16 + 1 + 2 = 55 chars.
    if (value.size() != 55 || value[0] != '0' || value[1] != '0' ||
        value[2] != '-' || value[35] != '-' || value[52] != '-')
    {
        return false;
    }
    TraceContext parsed;
    if (!decodeHex(value.substr(3, 32), parsed.traceId.data(), 16) ||
        !decodeHex(value.substr(36, 16), parsed.spanId.data(), 8))
    {
        return false;
    }
    uint8_t flags = 0;
    if (!decodeHex(value.substr(53, 2), &flags, 1))
        return false;
    if (!parsed.isValid())
        return false;
    parsed.flags = flags;
    parsed.sampled = (flags & 0x01) != 0;
    out = std::move(parsed);
    return true;
}

std::string formatTraceparent(const TraceContext &ctx)
{
    if (!ctx.isValid())
        return std::string();
    std::string out;
    out.reserve(55);
    out += "00-";
    appendHex(ctx.traceId.data(), ctx.traceId.size(), out);
    out += '-';
    appendHex(ctx.spanId.data(), ctx.spanId.size(), out);
    out += '-';
    static constexpr char kHex[] = "0123456789abcdef";
    out += kHex[(ctx.flags >> 4) & 0xf];
    out += kHex[ctx.flags & 0xf];
    return out;
}

bool makeChildTraceContext(const TraceContext &parent, TraceContext &child)
{
    if (!parent.isValid())
    {
        child = TraceContext{};
        return false;
    }
    child = parent;
    if (!randomNonZeroBytes(child.spanId.data(), child.spanId.size()))
    {
        child = TraceContext{};
        return false;
    }
    child.sampled = (child.flags & 0x01) != 0;
    return true;
}

bool makeRootTraceContext(TraceContext &out, bool sampled)
{
    out = TraceContext{};
    if (!randomNonZeroBytes(out.traceId.data(), out.traceId.size()) ||
        !randomNonZeroBytes(out.spanId.data(), out.spanId.size()))
    {
        out = TraceContext{};
        return false;
    }
    out.flags = sampled ? 0x01 : 0x00;
    out.sampled = sampled;
    return true;
}

const TraceContext *getCurrentTraceContext()
{
    return hasCurrentTraceContext ? &currentTraceContext : nullptr;
}

void setCurrentTraceContext(const TraceContext &ctx)
{
    currentTraceContext = ctx;
    // flags is authoritative; keep the sampled mirror in sync.
    currentTraceContext.sampled = (ctx.flags & 0x01) != 0;
    hasCurrentTraceContext = true;
}

void clearCurrentTraceContext()
{
    currentTraceContext = TraceContext{};
    hasCurrentTraceContext = false;
}

}  // namespace utils

namespace plugin
{

void Tracing::initAndStart(const Json::Value &config)
{
    generateRootContext_ = config.get("generate_root_context", true).asBool();
    rootSampled_ = config.get("root_sampled", true).asBool();
    propagateResponse_ = config.get("propagate_response", true).asBool();
    propagateBaggage_ = config.get("propagate_baggage", true).asBool();

    std::weak_ptr<Tracing> weakPtr = shared_from_this();
    // Observer form: runs before routing on the accepting IO
    // thread for every HTTP and WebSocket-upgrade request, and
    // cannot short-circuit the chain.
    drogon::app().registerPreRoutingAdvice(
        [weakPtr](const drogon::HttpRequestPtr &req) {
            auto thisPtr = weakPtr.lock();
            if (!thisPtr)
            {
                drogon::utils::clearCurrentTraceContext();
                return;
            }
            thisPtr->onRequest(req);
        });
    drogon::app().registerPreSendingAdvice(
        [weakPtr](const drogon::HttpRequestPtr &req,
                  const drogon::HttpResponsePtr &resp) {
            auto thisPtr = weakPtr.lock();
            if (!thisPtr)
            {
                clearMatchedCurrentContext(req);
                return;
            }
            thisPtr->onPreSending(req, resp);
        });
}

void Tracing::shutdown()
{
    LOG_TRACE << "Tracing plugin is shutdown!";
}

void Tracing::onRequest(const drogon::HttpRequestPtr &req)
{
    utils::TraceContext parent;
    utils::TraceContext ctx;
    if (utils::parseTraceparent(req->getHeader("traceparent"), parent))
    {
        const auto tracestate =
            utils::trim(std::string_view(req->getHeader("tracestate")));
        if (isUsableTracestate(tracestate))
            parent.tracestate.assign(tracestate);
        if (propagateBaggage_)
        {
            const auto baggage =
                utils::trim(std::string_view(req->getHeader("baggage")));
            if (isUsableBaggage(baggage))
                parent.baggage.assign(baggage);
        }
        if (!utils::makeChildTraceContext(parent, ctx))
        {
            LOG_ERROR << "Tracing: CSPRNG failure, dropping context";
            utils::clearCurrentTraceContext();
            return;
        }
    }
    else if (generateRootContext_)
    {
        // No valid parent: tracestate/baggage are discarded with
        // the parent per the W3C propagation rules.
        if (!utils::makeRootTraceContext(ctx, rootSampled_))
        {
            LOG_ERROR << "Tracing: CSPRNG failure, dropping context";
            utils::clearCurrentTraceContext();
            return;
        }
    }
    else
    {
        utils::clearCurrentTraceContext();
        return;
    }
    utils::setCurrentTraceContext(ctx);
    if (auto attrs = req->attributes())
    {
        attrs->insert(traceContextAttributeKey(), ctx);
    }
}

void Tracing::onPreSending(const drogon::HttpRequestPtr &req,
                           const drogon::HttpResponsePtr &resp)
{
    // Echo from the per-request attribute, never from the
    // thread-local slot: a sync-advice or OPTIONS("*") response
    // reaches this advice without an attribute (no pre-routing
    // observer ran) and must not inherit a stale context.
    if (resp && propagateResponse_ &&
        resp->getHeader("traceparent").empty())
    {
        if (auto attrs = req ? req->attributes() : nullptr)
        {
            const std::string key = traceContextAttributeKey();
            if (attrs->find(key))
            {
                const auto &ctx =
                    attrs->get<utils::TraceContext>(key);
                if (ctx.isValid())
                {
                    resp->addHeader("traceparent",
                                    utils::formatTraceparent(ctx));
                }
            }
        }
    }
    clearMatchedCurrentContext(req);
}

}  // namespace plugin
}  // namespace drogon
