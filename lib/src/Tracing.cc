#include <drogon/plugins/Tracing.h>

#include <drogon/HttpAppFramework.h>
#include <drogon/utils/Utilities.h>
#include <ultrantor/utils/Logger.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace
{
constexpr std::size_t kMaxTracestateSize = 512;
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
struct EntropyPool
{
    uint8_t bytes[256];
    std::size_t used{sizeof(bytes)};
};
thread_local EntropyPool entropyPool;
bool fillRandomBytes(uint8_t *ptr, std::size_t len)
{
    if (len > sizeof(entropyPool.bytes))
    {
        return drogon::utils::secureRandomBytes(ptr, len);
    }
    if (entropyPool.used + len > sizeof(entropyPool.bytes))
    {
        if (!drogon::utils::secureRandomBytes(entropyPool.bytes,
                                              sizeof(entropyPool.bytes)))
        {
            return false;
        }
        entropyPool.used = 0;
    }
    std::memcpy(ptr, entropyPool.bytes + entropyPool.used, len);
    entropyPool.used += len;
    return true;
}
bool randomNonZeroBytes(uint8_t *ptr, std::size_t len)
{
    for (int attempt = 0; attempt < kRandomAttempts; ++attempt)
    {
        if (fillRandomBytes(ptr, len) && !allZero(ptr, len))
        {
            return true;
        }
    }
    return false;
}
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
bool isUsableTracestate(std::string_view value)
{
    return !value.empty() && value.size() <= kMaxTracestateSize &&
           !containsForbiddenCtl(value);
}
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
constexpr std::size_t kMaxSpanNameSize = 256;
constexpr std::size_t kMaxInFlightSpans = 65536;
constexpr const char *kInFlightServerSpanKey = "drogon.inFlightServerSpan";
struct ClockStamp
{
    int64_t unixNano{0};
    std::chrono::steady_clock::time_point steady{};
};

ClockStamp stampNow()
{
    const auto sys = std::chrono::system_clock::now();
    ClockStamp stamp;
    stamp.unixNano = std::chrono::duration_cast<
                         std::chrono::nanoseconds>(sys.time_since_epoch())
                         .count();
    stamp.steady = std::chrono::steady_clock::now();
    return stamp;
}

int64_t finishedUnixNano(const ClockStamp &stamp)
{
    const auto elapsed = std::chrono::duration_cast<
        std::chrono::nanoseconds>(std::chrono::steady_clock::now() -
                                  stamp.steady)
                             .count();
    return stamp.unixNano + elapsed;
}
std::atomic<bool> &spanRecordingFlag()
{
    static std::atomic<bool> enabled{false};
    return enabled;
}
struct FinishedSpanRing
{
    std::mutex mutex;
    std::deque<drogon::utils::SpanRecord> spans;
    size_t capacity{4096};
    std::atomic<size_t> dropped{0};
};

FinishedSpanRing &spanRing()
{
    static FinishedSpanRing ring;
    return ring;
}

void pushFinishedSpan(drogon::utils::SpanRecord record)
{
    if (allZero(record.traceId.data(), record.traceId.size()) ||
        allZero(record.spanId.data(), record.spanId.size()))
    {
        return;
    }
    if (record.name.size() > kMaxSpanNameSize)
        record.name.resize(kMaxSpanNameSize);
    auto &ring = spanRing();
    std::lock_guard<std::mutex> lock(ring.mutex);
    while (ring.spans.size() >= ring.capacity && !ring.spans.empty())
    {
        ring.spans.pop_front();
        ring.dropped.fetch_add(1, std::memory_order_relaxed);
    }
    if (ring.spans.size() < ring.capacity)
        ring.spans.push_back(std::move(record));
    else
        ring.dropped.fetch_add(1, std::memory_order_relaxed);
}
struct SpanIdHash
{
    size_t operator()(const std::array<uint8_t, 8> &id) const noexcept
    {
        uint64_t value = 0;
        std::memcpy(&value, id.data(), sizeof(value));
        return static_cast<size_t>(value ^ (value >> 32));
    }
};

struct InFlightSpan
{
    drogon::utils::TraceContext ctx;
    drogon::utils::TraceContext parent;
    bool hasThreadParent{false};
    bool hasParentSpan{false};
    std::string name;
    drogon::utils::SpanKind kind{drogon::utils::SpanKind::Internal};
    ClockStamp stamp;
};

std::mutex &inFlightMutex()
{
    static std::mutex mutex;
    return mutex;
}

std::unordered_map<std::array<uint8_t, 8>, InFlightSpan, SpanIdHash> &
inFlightSpans()
{
    static std::unordered_map<std::array<uint8_t, 8>, InFlightSpan, SpanIdHash>
        spans;
    return spans;
}

bool registerInFlightSpan(std::string name,
                          drogon::utils::SpanKind kind,
                          const drogon::utils::TraceContext &child,
                          const drogon::utils::TraceContext &parent,
                          bool hasThreadParent)
{
    auto &spans = inFlightSpans();
    std::lock_guard<std::mutex> lock(inFlightMutex());
    if (spans.size() >= kMaxInFlightSpans)
    {
        spanRing().dropped.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    InFlightSpan entry;
    entry.ctx = child;
    entry.parent = parent;
    entry.hasThreadParent = hasThreadParent;
    entry.hasParentSpan = parent.isValid();
    entry.name = std::move(name);
    entry.kind = kind;
    entry.stamp = stampNow();
    spans[child.spanId] = std::move(entry);
    return true;
}
bool finishRegisteredSpan(const drogon::utils::TraceContext &ctx,
                          bool clientOnly,
                          uint16_t httpStatus = 0)
{
    InFlightSpan entry;
    {
        auto &spans = inFlightSpans();
        std::lock_guard<std::mutex> lock(inFlightMutex());
        auto iter = spans.find(ctx.spanId);
        if (iter == spans.end() ||
            (clientOnly && iter->second.kind !=
                               drogon::utils::SpanKind::Client))
        {
            return false;
        }
        entry = std::move(iter->second);
        spans.erase(iter);
    }
    drogon::utils::SpanRecord record;
    record.traceId = entry.ctx.traceId;
    record.spanId = entry.ctx.spanId;
    if (entry.hasParentSpan)
    {
        record.parentSpanId = entry.parent.spanId;
        record.hasParent = true;
    }
    record.kind = entry.kind;
    record.name = std::move(entry.name);
    record.startUnixNano = entry.stamp.unixNano;
    record.endUnixNano = finishedUnixNano(entry.stamp);
    record.sampled = entry.ctx.sampled;
    record.httpStatus = httpStatus;
    pushFinishedSpan(std::move(record));
    const auto *current = drogon::utils::getCurrentTraceContext();
    if (current && current->traceId == entry.ctx.traceId &&
        current->spanId == entry.ctx.spanId)
    {
        if (entry.hasThreadParent)
            drogon::utils::setCurrentTraceContext(entry.parent);
        else
            drogon::utils::clearCurrentTraceContext();
    }
    return true;
}
struct InFlightServerSpan
{
    drogon::utils::SpanRecord record;
    ClockStamp stamp;
};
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
    const auto ctx =
        attrs->get<std::shared_ptr<const drogon::utils::TraceContext>>(key);
    const auto *current = drogon::utils::getCurrentTraceContext();
    if (ctx && current && current->traceId == ctx->traceId &&
        current->spanId == ctx->spanId)
    {
        drogon::utils::clearCurrentTraceContext();
    }
}
}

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
    currentTraceContext.sampled = (ctx.flags & 0x01) != 0;
    hasCurrentTraceContext = true;
}

void clearCurrentTraceContext()
{
    currentTraceContext = TraceContext{};
    hasCurrentTraceContext = false;
}

SpanScope::SpanScope(std::string name, SpanKind kind)
{
    if (!spanRecordingEnabled())
        return;
    const TraceContext *current = getCurrentTraceContext();
    TraceContext child;
    TraceContext parent;
    bool hasThreadParent = current != nullptr;
    if (current && current->isValid())
    {
        parent = *current;
        if (!makeChildTraceContext(parent, child))
            return;
    }
    else
    {
        if (current)
            parent = *current;
        if (!makeRootTraceContext(child, true))
            return;
    }
    context_ = child;
    parent_ = parent;
    hasThreadParent_ = hasThreadParent;
    live_ = true;
    setCurrentTraceContext(child);
    if (child.sampled)
    {
        registerInFlightSpan(std::move(name),
                             kind,
                             child,
                             parent,
                             hasThreadParent);
    }
}

SpanScope::SpanScope(SpanScope &&other) noexcept
    : context_(std::move(other.context_)),
      parent_(std::move(other.parent_)),
      hasThreadParent_(other.hasThreadParent_),
      live_(other.live_),
      finished_(other.finished_)
{
    other.live_ = false;
    other.finished_ = true;
}

SpanScope &SpanScope::operator=(SpanScope &&other) noexcept
{
    if (this != &other)
    {
        finish();
        context_ = std::move(other.context_);
        parent_ = std::move(other.parent_);
        hasThreadParent_ = other.hasThreadParent_;
        live_ = other.live_;
        finished_ = other.finished_;
        other.live_ = false;
        other.finished_ = true;
    }
    return *this;
}

SpanScope::~SpanScope()
{
    finish();
}

void SpanScope::finish(uint16_t httpStatus)
{
    if (!live_ || finished_)
        return;
    finished_ = true;
    if (context_.isValid() &&
        finishRegisteredSpan(context_, false, httpStatus))
    {
        return;
    }
    const TraceContext *current = getCurrentTraceContext();
    if (current && current->traceId == context_.traceId &&
        current->spanId == context_.spanId)
    {
        if (hasThreadParent_)
            setCurrentTraceContext(parent_);
        else
            clearCurrentTraceContext();
    }
}

SpanScope recordClientSpanStart(std::string name)
{
    return SpanScope(std::move(name), SpanKind::Client);
}

void finishClientSpan(const TraceContext &ctx, uint16_t httpStatus)
{
    if (ctx.isValid())
        finishRegisteredSpan(ctx, true, httpStatus);
}

size_t drainFinishedSpans(size_t maxN, std::vector<SpanRecord> &out)
{
    auto &ring = spanRing();
    std::lock_guard<std::mutex> lock(ring.mutex);
    const size_t take = std::min(maxN, ring.spans.size());
    out.reserve(out.size() + take);
    for (size_t i = 0; i < take; ++i)
    {
        out.push_back(std::move(ring.spans.front()));
        ring.spans.pop_front();
    }
    return take;
}

size_t pendingFinishedSpans()
{
    auto &ring = spanRing();
    std::lock_guard<std::mutex> lock(ring.mutex);
    return ring.spans.size();
}

size_t droppedFinishedSpans()
{
    return spanRing().dropped.load(std::memory_order_relaxed);
}

bool spanRecordingEnabled()
{
    return spanRecordingFlag().load(std::memory_order_relaxed);
}

void setSpanRecordingEnabled(bool enabled)
{
    spanRecordingFlag().store(enabled, std::memory_order_relaxed);
}

void setSpanBufferCapacity(size_t capacity)
{
    auto &ring = spanRing();
    std::lock_guard<std::mutex> lock(ring.mutex);
    ring.capacity = capacity;
    while (ring.spans.size() > ring.capacity)
    {
        ring.spans.pop_front();
        ring.dropped.fetch_add(1, std::memory_order_relaxed);
    }
}

}

namespace plugin
{

void Tracing::initAndStart(const JsonValue &config)
{
    const auto readBool = [&config](const char *key, bool fallback) {
        const JsonValue *value = config.find(key);
        if (value == nullptr)
            return fallback;
        if (!value->isBool())
        {
            LOG_ERROR << "Tracing: '" << key
                      << "' must be a boolean; using default "
                      << (fallback ? "true" : "false");
            return fallback;
        }
        return value->asBool();
    };
    generateRootContext_ = readBool("generate_root_context", true);
    rootSampled_ = readBool("root_sampled", true);
    propagateResponse_ = readBool("propagate_response", true);
    propagateBaggage_ = readBool("propagate_baggage", true);
    recordSpans_ = readBool("record_spans", false);
    {
        int64_t configured = 4096;
        if (const JsonValue *value = config.find("span_buffer_size"))
        {
            if (value->isIntegral() || value->isUInt())
                configured = value->asInt64();
            else
                LOG_ERROR << "Tracing: span_buffer_size must be an "
                             "integer; using default 4096";
        }
        if (configured < 64)
            spanBufferSize_ = 64;
        else if (configured > 1048576)
            spanBufferSize_ = 1048576;
        else
            spanBufferSize_ = static_cast<size_t>(configured);
    }
    utils::setSpanBufferCapacity(spanBufferSize_);
    utils::setSpanRecordingEnabled(recordSpans_);

    std::weak_ptr<Tracing> weakPtr = shared_from_this();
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
    utils::setSpanRecordingEnabled(false);
    LOG_TRACE << "Tracing plugin is shutdown!";
}

void Tracing::onRequest(const drogon::HttpRequestPtr &req)
{
    utils::TraceContext parent;
    utils::TraceContext ctx;
    utils::TraceContext parentSpan;
    bool hasParentSpan = false;
    if (utils::parseTraceparent(req->getHeader("traceparent"), parent))
    {
        parentSpan = parent;
        hasParentSpan = true;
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
        attrs->insert(traceContextAttributeKey(),
                      std::make_shared<const utils::TraceContext>(ctx));
        if (utils::spanRecordingEnabled() && ctx.sampled)
        {
            InFlightServerSpan inFlight;
            inFlight.record.traceId = ctx.traceId;
            inFlight.record.spanId = ctx.spanId;
            if (hasParentSpan)
            {
                inFlight.record.parentSpanId = parentSpan.spanId;
                inFlight.record.hasParent = true;
            }
            inFlight.record.kind = utils::SpanKind::Server;
            const char *method = req->methodString();
            inFlight.record.httpMethod = method != nullptr ? method : "";
            inFlight.record.name = inFlight.record.httpMethod + " " +
                                   req->path();
            inFlight.record.sampled = true;
            inFlight.stamp = stampNow();
            inFlight.record.startUnixNano = inFlight.stamp.unixNano;
            attrs->insert(kInFlightServerSpanKey, std::move(inFlight));
        }
    }
}

void Tracing::onPreSending(const drogon::HttpRequestPtr &req,
                           const drogon::HttpResponsePtr &resp)
{
    finishServerSpan(req, resp);
    if (resp && propagateResponse_ &&
        resp->getHeader("traceparent").empty())
    {
        if (auto attrs = req ? req->attributes() : nullptr)
        {
            const std::string key = traceContextAttributeKey();
            if (attrs->find(key))
            {
                const auto ctx = attrs->get<
                    std::shared_ptr<const utils::TraceContext>>(key);
                if (ctx && ctx->isValid())
                {
                    resp->addHeader("traceparent",
                                    utils::formatTraceparent(*ctx));
                }
            }
        }
    }
    clearMatchedCurrentContext(req);
}

void Tracing::finishServerSpan(const drogon::HttpRequestPtr &req,
                               const drogon::HttpResponsePtr &resp)
{
    if (!utils::spanRecordingEnabled() || !req)
        return;
    auto attrs = req->attributes();
    if (!attrs || !attrs->find(kInFlightServerSpanKey))
        return;
    auto inFlight = attrs->get<InFlightServerSpan>(kInFlightServerSpanKey);
    auto &record = inFlight.record;
    record.endUnixNano = finishedUnixNano(inFlight.stamp);
    if (resp)
        record.httpStatus =
            static_cast<uint16_t>(resp->getStatusCode());
    const char *method = req->methodString();
    if (method != nullptr)
        record.httpMethod = method;
    static const std::string kRoutePatternKey = "drogon.routePattern";
    if (attrs->find(kRoutePatternKey))
    {
        const auto &route = attrs->get<std::string>(kRoutePatternKey);
        if (!route.empty())
            record.route = route;
    }
    record.name = record.httpMethod + " " +
                  (record.route.empty() ? req->path() : record.route);
    pushFinishedSpan(std::move(record));
}

}
}
