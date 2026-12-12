#pragma once

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/plugins/Plugin.h>
#include <cstdint>
#include <memory>
#include <string>

namespace drogon
{
namespace plugin
{
/**
 * @brief Adds a fixed set of security response headers to every
 * response the framework sends, without ever overwriting a header
 * the application already set.
 *
 * Mechanism (plugin plus pre-sending advice): the post-handling
 * advice is not sufficient for a security baseline, because
 * HttpServer only runs it inside httpRequestHandling (matched
 * controller handlers and their cached responses). Static-file
 * responses, 404/405 responses, pre-routing short-circuits, and
 * the built-in OPTIONS answers bypass it. The pre-sending advice
 * runs in HttpServer::handleResponse for every response that
 * reaches the connection, including exception-handler responses,
 * static files, and WebSocket upgrade answers, which is the
 * latest point at which a header can still be added. This plugin
 * therefore registers exactly one pre-sending advice and reads
 * the request there for the TLS check. Two documented gaps
 * remain outside any advice: responses produced by a sync advice
 * (or the canonical-path 403) are buffered before handleResponse
 * and never pass pre-sending advices, and the legacy
 * handleHttpOptions path is covered by pre-sending like
 * everything else that reaches handleResponse.
 *
 * Never-overwrite rule: a header is added only when the response
 * does not already carry it (getHeader returns empty). Handlers
 * that set their own Content-Security-Policy per route keep
 * theirs; this plugin fills gaps only. The one exception to
 * "fill gaps" is Strict-Transport-Security on plain HTTP
 * connections: it is never emitted there, even if configured,
 * because RFC 6797 forbids HSTS over plaintext transports (a
 * network attacker could strip or inject it) and browsers ignore
 * it. The check is HttpRequest::isOnSecureConnection(), which
 * reflects the actual accepted connection, not a proxy header.
 *
 * Headers (config key, default, emission):
 * - X-Content-Type-Options: "content_type_options" (bool,
 *   default true). Emits "nosniff". False omits the header.
 * - X-Frame-Options: "x_frame_options" (string, default
 *   "SAMEORIGIN"). Accepts "DENY" and "SAMEORIGIN" case-
 *   insensitively and "off" (or empty) to omit. Any other value
 *   is logged and falls back to "SAMEORIGIN".
 * - Referrer-Policy: "referrer_policy" (string, default
 *   "strict-origin-when-cross-origin"). Accepts the eight
 *   registered tokens (no-referrer, no-referrer-when-downgrade,
 *   origin, origin-when-cross-origin, same-origin,
 *   strict-origin, strict-origin-when-cross-origin, unsafe-url)
 *   case-insensitively, plus "off" to omit. Unknown tokens are
 *   logged and fall back to the default because browsers ignore
 *   invalid tokens silently.
 * - Strict-Transport-Security: "strict_transport_security"
 *   (bool or object, default enabled with max-age 31536000,
 *   includeSubDomains on, preload off). Object form:
 *   {"enabled": bool, "max_age": seconds, "include_sub_domains":
 *   bool, "preload": bool}. Emitted only on TLS connections as
 *   "max-age=N[; includeSubDomains][; preload]". max_age 0 is
 *   valid and means "forget any stored policy"; negative values
 *   are logged and fall back to the default; values above
 *   63072000 (2 years) are clamped. "preload": true forces
 *   includeSubDomains on (with a warning) because the browser
 *   preload-list requirements demand it. Boolean false disables
 *   the header entirely; boolean true selects the defaults.
 * - Content-Security-Policy: "content_security_policy" (string,
 *   default empty = omitted). Emitted verbatim after trimming.
 *   Values containing control characters (below 0x20 other than
 *   tab, or 0x7f) are rejected with an error log and the header
 *   is omitted, so a malformed config can never inject response
 *   splitting. Per-route headers set by handlers always win.
 * - Permissions-Policy: "permissions_policy" (string, default
 *   empty = omitted). Same validation and verbatim emission as
 *   Content-Security-Policy.
 * - "enabled" (bool, default true): when false, no advice is
 *   registered and the plugin is inert.
 *
 * No other headers are touched. In particular the deprecated
 * X-XSS-Protection is deliberately not emitted: modern browsers
 * ignore it and its auditor historically introduced vulnerabilities.
 *
 * Example plugins config entry:
 *
 *   {
 *     "name": "drogon::plugin::SecurityHeaders",
 *     "dependencies": [],
 *     "config": {
 *       "x_frame_options": "DENY",
 *       "referrer_policy": "strict-origin-when-cross-origin",
 *       "strict_transport_security": {
 *         "enabled": true,
 *         "max_age": 31536000,
 *         "include_sub_domains": true,
 *         "preload": false
 *       },
 *       "content_security_policy": "default-src 'self'; frame-ancestors 'none'",
 *       "permissions_policy": "camera=(), microphone=(), geolocation=()"
 *     }
 *   }
 */
class DROGON_EXPORT SecurityHeaders
    : public drogon::Plugin<SecurityHeaders>,
      public std::enable_shared_from_this<SecurityHeaders>
{
  public:
    SecurityHeaders()
    {
    }

    ~SecurityHeaders() override = default;

    void initAndStart(const Json::Value &config) override;
    void shutdown() override;

    /// True when the config enabled this plugin.
    bool enabled() const
    {
        return enabled_;
    }

    /// Configured X-Frame-Options value, or empty when omitted.
    const std::string &xFrameOptions() const
    {
        return xFrameOptions_;
    }

    /// Configured Referrer-Policy value, or empty when omitted.
    const std::string &referrerPolicy() const
    {
        return referrerPolicy_;
    }

    const std::string &contentSecurityPolicy() const
    {
        return contentSecurityPolicy_;
    }

    const std::string &permissionsPolicy() const
    {
        return permissionsPolicy_;
    }

    /// Fully rendered Strict-Transport-Security value, or empty
    /// when disabled. TLS-only emission is decided per request.
    const std::string &strictTransportSecurity() const
    {
        return strictTransportSecurityValue_;
    }

  private:
    void onPreSending(const HttpRequestPtr &req,
                      const HttpResponsePtr &resp);

    static void addIfAbsent(const HttpResponsePtr &resp,
                            const char *field,
                            const std::string &value);

    bool enabled_{true};
    bool contentTypeOptions_{true};
    std::string xFrameOptions_{"SAMEORIGIN"};
    std::string referrerPolicy_{"strict-origin-when-cross-origin"};
    bool hstsEnabled_{true};
    std::string strictTransportSecurityValue_;
    std::string contentSecurityPolicy_;
    std::string permissionsPolicy_;
};
}  // namespace plugin
}  // namespace drogon
