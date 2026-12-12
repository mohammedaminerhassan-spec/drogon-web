#pragma once

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/plugins/Plugin.h>
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace drogon
{
namespace utils
{

/**
 * @brief W3C Trace Context carried by one span.
 *
 * traceId and spanId hold the raw bytes (16 and 8 bytes); all-zero
 * values are invalid per the W3C Trace Context specification.
 * flags is the authoritative sampled bitfield (bit 0 = sampled);
 * sampled mirrors flags bit 0 and is rewritten from flags by
 * setCurrentTraceContext() and by every factory in this header.
 * tracestate holds the vendor list verbatim (at most 512 bytes,
 * no control characters) or is empty. baggage holds a validated
 * verbatim Baggage header value or is empty.
 */
struct TraceContext
{
    std::array<uint8_t, 16> traceId{};
    std::array<uint8_t, 8> spanId{};
    bool sampled{false};
    uint8_t flags{0};
    std::string tracestate;
    std::string baggage;

    bool isValid() const;
};

/**
 * @brief Strict W3C traceparent parser (version 00 only).
 *
 * Accepts exactly 55 characters after trimming surrounding SP/HTAB:
 * "00-" + 32 lowercase hex + "-" + 16 lowercase hex + "-" + 2
 * lowercase hex. Uppercase hex, a version other than 00, extra
 * suffix data, an all-zero trace-id, or an all-zero span-id are
 * all rejected. On return false, @p out is reset to an empty
 * context. tracestate and baggage are not set by this function;
 * they must not be trusted from a rejected traceparent.
 */
DROGON_EXPORT bool parseTraceparent(std::string_view traceparent,
                                    TraceContext &out);

/**
 * @brief Serializes @p ctx as a version-00 traceparent value.
 * Returns an empty string when @p ctx has invalid ids.
 */
DROGON_EXPORT std::string formatTraceparent(const TraceContext &ctx);

/**
 * @brief Builds a child context: same trace-id, flags, tracestate
 * and baggage as @p parent, with a fresh CSPRNG span-id. Returns
 * false (and resets @p child) when @p parent is invalid or the
 * CSPRNG fails; callers must not invent a weak span-id instead.
 */
DROGON_EXPORT bool makeChildTraceContext(const TraceContext &parent,
                                         TraceContext &child);

/**
 * @brief Builds a root context with fresh CSPRNG trace-id and
 * span-id. Returns false (and resets @p out) on CSPRNG failure.
 */
DROGON_EXPORT bool makeRootTraceContext(TraceContext &out, bool sampled);

/**
 * @brief Returns the calling thread current context, or nullptr
 * when no context is active on this thread.
 *
 * The returned pointer borrows thread-local storage: it stays
 * valid only until the next set/clear on this thread. Copy the
 * value when it must survive a suspension point. The context does
 * not propagate across threads, coroutines, or event-loop hops by
 * itself; see drogon::plugin::Tracing.
 */
DROGON_EXPORT const TraceContext *getCurrentTraceContext();

/**
 * @brief Sets the calling thread current context (copy).
 *
 * Intended for the Tracing plugin, for tests, and for handlers
 * that restore a captured context after an async hop. flags is
 * authoritative: sampled is rewritten from flags bit 0.
 */
DROGON_EXPORT void setCurrentTraceContext(const TraceContext &ctx);

/**
 * @brief Clears the calling thread current context, if any.
 * Intended for the Tracing plugin request-end path.
 */
DROGON_EXPORT void clearCurrentTraceContext();

}  // namespace utils

namespace plugin
{
/**
 * @brief W3C Trace Context propagation plugin.
 *
 * Per request, on the IO thread that accepted the request:
 * 1. A pre-routing observer parses traceparent/tracestate/baggage.
 *    A valid parent yields a SERVER child span (new span-id, same
 *    trace-id, flags preserved, tracestate and baggage kept). A
 *    missing or invalid parent yields a fresh root context when
 *    generate_root_context is on (the default), and no context
 *    when it is off; tracestate/baggage without a valid parent
 *    are discarded either way.
 * 2. The SERVER context becomes the thread-local current context
 *    (drogon::utils::getCurrentTraceContext()) and is also stored
 *    in the request attributes under traceContextAttributeKey(),
 *    so handlers can capture it before a suspension point.
 * 3. A pre-sending advice echoes the SERVER span as the response
 *    traceparent header (unless the handler already set one) and
 *    clears the thread-local slot when it still holds this
 *    request context.
 *
 * HttpClientImpl reads the thread-local context at send time and
 * injects a fresh CLIENT child span. No header is invented when
 * no context is active on the sending thread.
 *
 * Limitation: thread-local storage does not follow coroutines,
 * thread-pool hops, or event-loop hops automatically. A handler
 * that suspends (co_await a DB call, runInLoop to another thread)
 * and then calls HttpClient may observe no context, or, on a
 * shared IO thread, must capture the context first (from the
 * thread-local slot or the request attribute) and restore it with
 * drogon::utils::setCurrentTraceContext(). Clearing matched on
 * trace-id + span-id prevents a late response for request A from
 * clearing the context of request B on the same thread.
 *
 * Config keys (all optional):
 * - generate_root_context (bool, default true): mint a root
 *   trace-id when the incoming traceparent is absent/invalid.
 * - root_sampled (bool, default true): sampled flag for roots.
 * - propagate_response (bool, default true): echo traceparent on
 *   the response.
 * - propagate_baggage (bool, default true): store and forward the
 *   baggage header; when false baggage is dropped on ingress.
 */
class DROGON_EXPORT Tracing : public drogon::Plugin<Tracing>,
                              public std::enable_shared_from_this<Tracing>
{
  public:
    Tracing()
    {
    }

    void initAndStart(const Json::Value &config) override;
    void shutdown() override;

    /**
     * @brief Request attribute key holding the TraceContext value
     * stored by this plugin. Fetch with attributes()->find(key)
     * first, then attributes()->get<utils::TraceContext>(key).
     */
    static const char *traceContextAttributeKey()
    {
        return "drogon.traceContext";
    }

  private:
    void onRequest(const drogon::HttpRequestPtr &req);
    void onPreSending(const drogon::HttpRequestPtr &req,
                      const drogon::HttpResponsePtr &resp);
    bool generateRootContext_{true};
    bool rootSampled_{true};
    bool propagateResponse_{true};
    bool propagateBaggage_{true};
};
}  // namespace plugin
}  // namespace drogon
