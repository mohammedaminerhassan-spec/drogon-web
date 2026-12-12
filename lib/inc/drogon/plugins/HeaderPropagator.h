#pragma once

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/plugins/Plugin.h>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace drogon
{
namespace utils
{

/**
 * @brief Ordered set of propagated headers (lowercase names).
 *
 * Values are stored trimmed and validated (no control
 * characters). The map ordering makes injection order
 * deterministic across calls.
 */
using PropagatedHeaders = std::map<std::string, std::string>;

/**
 * @brief Per-request snapshot stored in request attributes.
 *
 * generation identifies the thread-local slot content that
 * belongs to this request, so the plugin can clear exactly its
 * own slot at response time (the pattern used by Tracing for
 * TraceContext). headers is the filtered map that was stored.
 */
struct PropagatedHeadersSnapshot
{
    PropagatedHeaders headers;
    uint64_t generation{0};
};

/**
 * @brief Returns the calling thread current propagated headers,
 * or nullptr when no propagation context is active on this
 * thread.
 *
 * The returned pointer borrows thread-local storage and stays
 * valid only until the next set/clear on this thread. Copy the
 * map when it must survive a suspension point. The context does
 * not propagate across threads, coroutines, or event-loop hops
 * by itself; capture PropagatedHeadersSnapshot from the request
 * attributes (plugin::HeaderPropagator::propagatedHeadersFromRequest
 * or the attribute key below) before a hop and restore it with
 * setCurrentPropagatedHeaders().
 */
DROGON_EXPORT const PropagatedHeaders *getCurrentPropagatedHeaders();

/**
 * @brief Stores @p headers as the calling thread current
 * context and returns its generation (non-zero), or 0 when no
 * valid entry remains (the slot is then cleared).
 *
 * Keys are lowercased and must be HTTP tokens; values are
 * trimmed and must not contain control characters (tab inside
 * the value is rejected as well); both limits from the plugin
 * documentation (at most 64 entries, at most 4096 bytes per
 * value) are enforced here so manual callers get the same
 * guarantees as captured requests. Invalid entries are dropped
 * silently; callers that need diagnostics should go through the
 * plugin capture path, which logs.
 */
DROGON_EXPORT uint64_t setCurrentPropagatedHeaders(
    const PropagatedHeaders &headers);

/**
 * @brief Clears the calling thread current context, if any.
 */
DROGON_EXPORT void clearCurrentPropagatedHeaders();

/**
 * @brief Clears the calling thread slot only when it still
 * carries @p generation. Returns true when a slot was cleared.
 * A late response for request A therefore cannot clear the
 * context of request B on a shared IO thread.
 */
DROGON_EXPORT bool clearCurrentPropagatedHeadersIfGeneration(
    uint64_t generation);

/**
 * @brief Injects the calling thread current propagated headers
 * into an outgoing client request.
 *
 * This is the client-side mechanism of the HeaderPropagator
 * plugin, modeled on the traceparent injection in
 * HttpClientImpl: a header the caller already set on @p req
 * always wins (checked through req->getHeader), nothing is
 * invented when no context is active, and the function is a
 * no-op for a null request. It is intended to be called from
 * HttpClientImpl::sendRequest (see the plugin documentation
 * below for the pending coordinator-side insertion); application
 * code may also call it directly before handing a request to a
 * client obtained in another way.
 */
DROGON_EXPORT void injectPropagatedHeaders(const HttpRequestPtr &req);

}  // namespace utils

namespace plugin
{
/**
 * @brief Propagates allowlisted request headers from the
 * inbound request to outbound HttpClient requests (the userver
 * headers-propagator equivalent).
 *
 * Server side, per request on the accepting IO thread:
 * 1. A pre-routing observer (the void overload, running before
 *    routing advices, exactly like Tracing) copies the
 *    configured headers that are present on the inbound request
 *    into the thread-local slot
 *    (utils::getCurrentPropagatedHeaders()) after trimming and
 *    rejecting control characters and oversized values, and
 *    stores a snapshot (map plus generation) in the request
 *    attributes under propagatedHeadersAttributeKey(). When the
 *    request carries none of the configured headers the slot is
 *    cleared, so a reused IO thread never leaks the previous
 *    request context.
 * 2. A pre-sending advice clears the thread-local slot only
 *    when it still carries this request generation.
 *
 * Client side: utils::injectPropagatedHeaders(req) adds every
 * current header the outgoing request does not already carry.
 * The intended call site is HttpClientImpl::sendRequest at send
 * time on the caller thread (the same evaluation point as its
 * traceparent injection), so a handler that simply calls a
 * client while its pre-routing context is live propagates
 * automatically. This plugin deliberately does not edit
 * HttpClientImpl.cc; until the coordinator-side insertion (two
 * one-line calls, documented in .agent-logs/middleware-pack.md)
 * lands, application code can call
 * utils::injectPropagatedHeaders(req) itself before sendRequest.
 *
 * Limitations (same class as Tracing): thread-local storage
 * does not follow coroutines, thread-pool hops, or event-loop
 * hops. A handler that suspends and then calls HttpClient on
 * another thread must capture the snapshot first
 * (propagatedHeadersFromRequest(req), or the thread-local map)
 * and restore it with utils::setCurrentPropagatedHeaders()
 * around the client call. Requests short-circuited by a sync
 * advice never run the pre-routing observer; their pre-sending
 * clear is a no-op and no context is invented for them.
 *
 * Config keys (all optional):
 * - enabled (bool, default true): when false, no advice is
 *   registered and the plugin is inert.
 * - headers (string or array of strings, default none): header
 *   names to propagate, case-insensitive, de-duplicated. Names
 *   must be HTTP tokens. Framing headers that would corrupt an
 *   outgoing request are refused at config time with an error
 *   log: host, content-length, content-encoding,
 *   transfer-encoding, connection, te, trailer, upgrade.
 *   Names suggesting credentials (containing "auth", "cookie",
 *   "api-key", "apikey", "token", or "secret") are allowed only
 *   deliberately: a warning is logged because propagation then
 *   forwards that credential to every downstream client call.
 *   At most 64 names are kept. An empty result logs a warning
 *   and registers nothing.
 *
 * Example plugins config entry:
 *
 *   {
 *     "name": "drogon::plugin::HeaderPropagator",
 *     "dependencies": [],
 *     "config": {
 *       "headers": ["x-request-id", "x-correlation-id", "x-tenant-id"]
 *     }
 *   }
 */
class DROGON_EXPORT HeaderPropagator
    : public drogon::Plugin<HeaderPropagator>,
      public std::enable_shared_from_this<HeaderPropagator>
{
  public:
    HeaderPropagator()
    {
    }

    ~HeaderPropagator() override = default;

    void initAndStart(const Json::Value &config) override;
    void shutdown() override;

    /// True when the config enabled this plugin (advices were
    /// registered).
    bool enabled() const
    {
        return enabled_;
    }

    /// Configured header names in normalized (lowercase) form,
    /// in config order.
    const std::vector<std::string> &headerNames() const
    {
        return headerNames_;
    }

    /**
     * @brief Request attribute key holding the
     * PropagatedHeadersSnapshot stored by this plugin. Fetch
     * with attributes()->find(key) first, then
     * attributes()->get<utils::PropagatedHeadersSnapshot>(key).
     */
    static const char *propagatedHeadersAttributeKey()
    {
        return "drogon.propagatedHeaders";
    }

    /**
     * @brief Returns the propagated headers captured for @p req
     * (a copy; empty when this plugin stored none, for example
     * because the request carried none of the configured
     * headers or was short-circuited before the observer ran).
     * Safe to call on any thread; the copy is what a handler
     * should carry across a suspension point.
     */
    static utils::PropagatedHeaders propagatedHeadersFromRequest(
        const HttpRequestPtr &req);

  private:
    void onRequest(const HttpRequestPtr &req);
    void onPreSending(const HttpRequestPtr &req);

    bool enabled_{true};
    std::vector<std::string> headerNames_;
};
}  // namespace plugin
}  // namespace drogon
