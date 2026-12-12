#pragma once

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/drogon_callbacks.h>
#include <drogon/plugins/Plugin.h>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace drogon
{
namespace plugin
{
/**
 * @brief Configuration-driven Cross-Origin Resource Sharing (CORS)
 * plugin.
 *
 * Mechanism (plugin plus advices, deliberately not HttpMiddleware):
 * an HttpMiddleware only runs for routes that list it in their
 * constraints (MiddlewaresFunction::createMiddlewares builds the
 * chain from binder middleware names, and HttpServer only enters
 * requestPassMiddlewares for matched routes). A global policy must
 * also cover handlers registered without middleware constraints,
 * static files, and automatic OPTIONS handling, so this plugin
 * registers two global advices instead:
 *
 * 1. A pre-routing advice (AdviceCallback form). A request that
 *    HttpRequest::isCorsPreflightRequest() accepts (OPTIONS with
 *    Origin and Access-Control-Request-Method) is answered here
 *    with a synthesized 204 (or a 400/403/405 rejection) and never
 *    reaches routing or the handler: HttpServer passes a non-null
 *    pre-routing response straight to handleResponse. Every other
 *    request continues the advice chain unchanged. Preflight
 *    handling therefore does not depend on the route accepting
 *    OPTIONS, which is exactly how browsers issue preflights.
 * 2. A pre-sending advice that decorates actual (non-preflight)
 *    CORS responses. Pre-sending is the last advice stage before
 *    the response is written (HttpServer::handleResponse), so it
 *    also decorates error, redirect, and static-file responses.
 *
 * Interplay with the built-in OPTIONS machinery: for a matched
 * route whose binder is reached, HttpServer::requestPreHandling
 * answers plain OPTIONS requests itself (legacy handleHttpOptions
 * reflects any Origin) unless the drogon.customCORShandling
 * attribute is set by HttpOptionsMiddleware. Genuine preflights
 * never reach that code while this plugin is enabled, because
 * stage 1 short-circuits them. A plain OPTIONS request (no
 * Access-Control-Request-Method) is not a preflight and is left
 * to the built-in path; if that path (or a handler, for example
 * HttpResponse::addCorsHeaders) already set
 * Access-Control-Allow-Origin, stage 2 respects it and changes
 * nothing. Do not attach HttpOptionsMiddleware for routes whose
 * preflights this plugin should own.
 *
 * Origin matching is strict string parsing, never substring or
 * regex matching. An origin is accepted only when it parses as
 * scheme "://" authority with a valid scheme token, a valid host
 * (non-empty DNS labels of letters/digits/hyphen, or a bracketed
 * IPv6 literal), and an optional numeric port in [1, 65535], with
 * no path, query, fragment, userinfo, whitespace, or comma.
 * Scheme and host compare case-insensitively (origins are
 * normalized to lowercase for comparison); the port compares
 * numerically and must be present on exactly the same terms: a
 * pattern without a port matches only an origin without a port.
 * Configured patterns:
 *
 * - "*" matches any syntactically valid origin.
 * - "null" matches only the serialized null origin (the literal
 *   value "null" sent by sandboxed frames and file pages).
 * - "scheme://host[:port]" matches exactly that origin.
 * - "scheme://*.suffix[:port]" matches any host that ends with
 *   "." + suffix and has at least one label before it, so
 *   https://*.example.com matches https://a.example.com and
 *   https://a.b.example.com (multi-label is allowed) but not
 *   https://example.com and not https://evilexample.com. The
 *   suffix must contain a dot (or be "localhost") and must not be
 *   an all-numeric address, so "*.com"-style patterns and numeric
 *   suffix tricks are rejected at config time.
 *
 * Credentials rule (Fetch): Access-Control-Allow-Origin: * must
 * never be emitted together with credentials. When
 * allow_credentials is true and the "*" pattern matches, the
 * specific request Origin is reflected instead. The null origin
 * is never reflected on a credentialed policy, not even through
 * "*": a credentialed response to Origin: null would expose data
 * to any sandboxed context, so such requests receive no
 * Access-Control-Allow-Origin at all. When credentials are off
 * and "*" matched, the literal "*" is emitted.
 *
 * Vary handling: every response this plugin touches carries the
 * Vary tokens its result depends on ("Origin" on actual
 * responses; "Origin, Access-Control-Request-Method,
 * Access-Control-Request-Headers" on preflights). Tokens are
 * merged into any handler-set Vary value with case-insensitive
 * de-duplication, never replacing it.
 *
 * Rejection responses (preflight only) mirror the built-in
 * HttpResponse::newOptionsResponse shape: empty body,
 * Cache-Control: no-store, X-Cors-Error diagnostic header, and
 * no Access-Control-Allow-* headers, so the browser blocks the
 * request. Actual requests from disallowed origins are never
 * rejected by this plugin; they simply receive no CORS headers,
 * which is the spec-compliant browser-side block.
 *
 * Config keys (all optional):
 * - enabled (bool, default true): when false, no advice is
 *   registered and the plugin is inert.
 * - allow_origins (string or array of strings, default none):
 *   origin patterns as described above. A bare string is treated
 *   as a one-element list (pass "*" here for any origin). When
 *   the key is absent or yields no valid pattern, no origin is
 *   allowed (secure-by-default deny) and a warning is logged.
 *   Invalid entries are logged and skipped.
 * - allow_methods (string or array of strings, default
 *   ["GET","HEAD","POST","PUT","PATCH","DELETE","OPTIONS"]):
 *   methods allowed for preflight Access-Control-Request-Method.
 *   A single string may be comma-separated. Entries must be HTTP
 *   tokens; "*" allows any method token (emitted as "*" without
 *   credentials, or as the reflected request method with
 *   credentials).
 * - allow_headers (string or array of strings, default unset):
 *   request headers allowed for preflight
 *   Access-Control-Request-Headers. When unset, every requested
 *   header that is itself a valid token is reflected. When set,
 *   every requested header must appear in the list
 *   (case-insensitive) or the preflight is rejected with 403.
 *   The single entry "*" means any header (emitted as "*" without
 *   credentials, reflected with credentials).
 * - expose_headers (string or array of strings, default empty):
 *   emitted as Access-Control-Expose-Headers on actual
 *   responses only. Empty means the header is omitted.
 * - allow_credentials (bool, default false): emit
 *   Access-Control-Allow-Credentials: true and reflect origins
 *   instead of "*".
 * - max_age (integer seconds, default 3600): emitted as
 *   Access-Control-Max-Age on successful preflights. Negative
 *   values omit the header; values above 86400 are clamped.
 * - allow_private_network (bool, default false): when true and a
 *   preflight carries Access-Control-Request-Private-Network:
 *   true, emit Access-Control-Allow-Private-Network: true.
 *
 * Example plugins config entry:
 *
 *   {
 *     "name": "drogon::plugin::Cors",
 *     "dependencies": [],
 *     "config": {
 *       "allow_origins": [
 *         "https://app.example.com",
 *         "https://*.example.com:8443",
 *         "http://localhost:3000"
 *       ],
 *       "allow_methods": ["GET", "POST", "PUT", "DELETE"],
 *       "allow_headers": ["Content-Type", "Authorization", "X-Request-Id"],
 *       "expose_headers": ["ETag", "X-Request-Id"],
 *       "allow_credentials": true,
 *       "max_age": 3600
 *     }
 *   }
 */
class DROGON_EXPORT Cors : public drogon::Plugin<Cors>,
                           public std::enable_shared_from_this<Cors>
{
  public:
    Cors()
    {
    }

    ~Cors() override = default;

    void initAndStart(const Json::Value &config) override;
    void shutdown() override;

    /// True when the config enabled this plugin (advices were
    /// registered). False means the plugin registered nothing.
    bool enabled() const
    {
        return enabled_;
    }

    bool allowCredentials() const
    {
        return allowCredentials_;
    }

    /// Configured preflight cache lifetime in seconds, or a
    /// negative value when Access-Control-Max-Age is omitted.
    int maxAgeSeconds() const
    {
        return maxAgeSeconds_;
    }

    /// Number of valid allow_origins patterns after parsing.
    std::size_t allowOriginCount() const;

  private:
    enum class OriginPatternKind
    {
        Exact,
        WildcardSubdomain,
        AnyOrigin,
        NullOrigin,
    };

    struct OriginPattern
    {
        OriginPatternKind kind{OriginPatternKind::Exact};
        /// Lowercased scheme; unused for AnyOrigin/NullOrigin.
        std::string scheme;
        /// Lowercased host for Exact; lowercased suffix (without
        /// the "*." prefix) for WildcardSubdomain.
        std::string host;
        /// Port when present in the pattern, otherwise -1.
        int port{-1};
    };

    void onPreRouting(const HttpRequestPtr &req,
                      AdviceCallback &&callback,
                      AdviceChainCallback &&chain);
    void onPreSending(const HttpRequestPtr &req,
                      const HttpResponsePtr &resp);

    enum class OriginMatch
    {
        NoMatch,
        /// Only the bare "*" pattern matched.
        AnyOrigin,
        /// An exact, wildcard-subdomain, or explicit "null"
        /// pattern matched: reflect the request Origin verbatim.
        SpecificOrigin,
    };

    /// Classifies the (already trimmed) Origin value against the
    /// configured patterns. SpecificOrigin outranks AnyOrigin when
    /// both kinds of pattern match.
    OriginMatch matchOrigin(const std::string &origin) const;

    bool methodAllowed(const std::string &requestedMethod) const;
    bool headersAllowed(const std::vector<std::string> &requested,
                        std::string &rejectedHeader) const;

    std::string allowMethodsHeaderValue(
        const std::string &requestedMethod) const;
    std::string allowHeadersHeaderValue(
        const std::vector<std::string> &requested) const;

    HttpResponsePtr makePreflightRejection(
        HttpStatusCode code,
        const std::string &diagnostic) const;

    bool enabled_{true};
    bool allowCredentials_{false};
    bool allowPrivateNetwork_{false};
    int maxAgeSeconds_{3600};
    std::vector<OriginPattern> allowOrigins_;
    std::vector<std::string> allowMethods_;
    bool allowMethodsWildcard_{false};
    /// Empty means "not configured": reflect requested headers.
    std::vector<std::string> allowHeaders_;
    bool allowHeadersConfigured_{false};
    bool allowHeadersWildcard_{false};
    std::vector<std::string> exposeHeaders_;
};
}  // namespace plugin
}  // namespace drogon
