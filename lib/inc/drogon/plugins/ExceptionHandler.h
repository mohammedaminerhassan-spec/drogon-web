#pragma once

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/plugins/Plugin.h>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace drogon
{
namespace plugin
{
/**
 * @brief Converts uncaught handler exceptions into JSON error
 * responses without leaking exception text to clients.
 *
 * Mechanism (plugin plus the framework exception handler slot):
 * handler exceptions do not need a middleware try/catch, because
 * the framework already funnels them to one place. HttpBinder
 * wraps handler invocation (sync and coroutine), path-parameter
 * conversion, and request-argument conversion in try/catch and
 * forwards every std::exception to internal::handleException,
 * which calls app().getExceptionHandler(). HttpCoroMiddleware
 * and HttpCoroFilter forward their exceptions to the same slot.
 * This plugin therefore installs itself with
 * app().setExceptionHandler(...) during initAndStart, which is
 * the single choke point. Responses produced here still pass
 * the post-handling and pre-sending advices like any other
 * response, so SecurityHeaders and Cors decoration applies.
 *
 * Known limits, verified in HttpAppFrameworkImpl, HttpBinder,
 * and MiddlewaresFunction:
 * - Exceptions that are not derived from std::exception are
 *   logged by the binder and dropped without a callback (the
 *   request stalls). The ExceptionHandler slot signature takes
 *   const std::exception&, so no plugin can intercept them here.
 * - A plain (non-coroutine) HttpMiddleware or HttpFilter that
 *   throws synchronously is not wrapped by the middleware chain
 *   runner, so it propagates on the IO thread outside this
 *   hook. Use HttpCoroMiddleware/HttpCoroFilter (which forward
 *   to this slot) or do not throw from plain filters.
 * - Exceptions thrown inside advices themselves are likewise
 *   outside this hook.
 * - Registering this plugin replaces any handler previously
 *   installed with setExceptionHandler before run() (plain
 *   assignment; last write wins). Set "enabled": false to keep
 *   a custom application handler instead. There is no supported
 *   way to chain to the previously installed handler, so this
 *   plugin wholly owns the slot while enabled.
 * - shutdown() cannot uninstall the slot (the framework offers
 *   no restore call). After plugin destruction the installed
 *   callback finds its weak_ptr expired and answers with the
 *   generic 500 JSON body built statically, so late in-flight
 *   exceptions still get a safe response during app drain.
 *
 * Response body (Content-Type application/json, Cache-Control
 * no-store):
 *
 *   {"error":"<code>","status":<http-status>[,"detail":"..."]}
 *
 * The exception what() text is logged server-side with the
 * demangled type name and request path, and is never copied to
 * the body, with one opt-in exception: mappings for bad-request
 * classes can set expose_what (or the global
 * expose_what_for_bad_request can be set to true for the
 * built-in bad-request classes only) to include "detail" with
 * what(). Database exception text routinely embeds SQL text and
 * driver messages, so it is never exposed under any setting.
 *
 * Default mapping table (first match wins):
 *   orm::ArgumentError                -> db bad-request class
 *   orm::DrogonDbException (any)      -> db_exception_status
 *   drogon::HttpException (coroutine) -> 502 bad_gateway
 *   std::invalid_argument             -> bad-request class
 *   std::domain_error                 -> bad-request class
 *   std::out_of_range                 -> bad-request class
 *   anything else (std::exception)    -> 500 internal_error
 *
 * ArgumentError is checked before the generic database rule
 * because it multiply-inherits std::invalid_argument and its
 * semantics are "bad argument", while the remaining database
 * types (including RangeError, a std::domain_error /
 * std::out_of_range relative) are dependency failures. The
 * check order above is implemented with dynamic_cast against
 * orm/Exception.h types, so it follows the real hierarchy.
 * HttpException exists only under __cpp_impl_coroutine
 * (HttpClient.h) and is compiled in conditionally.
 *
 * Config keys (all optional):
 * - enabled (bool, default true): when false, the framework
 *   handler slot is left untouched.
 * - db_exception_status (integer, default 503) and
 *   db_exception_error (string, default "service_unavailable"):
 *   mapping for DrogonDbException.
 * - bad_request_status (integer, default 400) and
 *   bad_request_error (string, default "bad_request"): mapping
 *   for the bad-request classes above.
 * - internal_error (string, default "internal_error"): error
 *   code for the 500 fallback.
 * - expose_what_for_bad_request (bool, default false): include
 *   what() as "detail" for the built-in bad-request classes.
 * - include_status_field (bool, default true): include the
 *   numeric "status" field in the body.
 * - mappings (array of objects, default none): explicit
 *   overrides checked, in order, before the default table (and
 *   before each other). Each entry requires:
 *     "type": one of "db_argument", "db", "invalid_argument",
 *             "domain_error", "out_of_range", "runtime_error",
 *             "http_client" (coroutine HttpException; without
 *             coroutine support it never matches)
 *     "status": integer HTTP status in [400, 599]
 *     "error": code matching [a-z][a-z0-9_-]*, at most 64 chars
 *     "expose_what": optional bool (default false)
 *   Invalid entries are logged and skipped. A status outside
 *   [400,599] or a malformed error code falls back per-key:
 *   invalid status uses the bad-request status for 4xx classes
 *   and 500 otherwise; an invalid error code falls back to the
 *   corresponding default code. Wrong-typed top-level scalars
 *   (db_exception_status etc.) fall back to their defaults with
 *   an error log.
 *
 * Example plugins config entry:
 *
 *   {
 *     "name": "drogon::plugin::ExceptionHandler",
 *     "dependencies": [],
 *     "config": {
 *       "db_exception_status": 503,
 *       "bad_request_status": 400,
 *       "mappings": [
 *         {"type": "out_of_range", "status": 422,
 *          "error": "unprocessable", "expose_what": false}
 *       ]
 *     }
 *   }
 */
class DROGON_EXPORT ExceptionHandler
    : public drogon::Plugin<ExceptionHandler>,
      public std::enable_shared_from_this<ExceptionHandler>
{
  public:
    ExceptionHandler()
    {
    }

    ~ExceptionHandler() override = default;

    void initAndStart(const Json::Value &config) override;
    void shutdown() override;

    /// True when the config enabled this plugin (the framework
    /// exception handler slot was replaced).
    bool enabled() const
    {
        return enabled_;
    }

  private:
    enum class ExceptionKind
    {
        DbArgument,
        Db,
        InvalidArgument,
        DomainError,
        OutOfRange,
        RuntimeError,
        HttpClient,
        Other,
    };

    struct Mapping
    {
        ExceptionKind kind{ExceptionKind::Other};
        int status{500};
        std::string error;
        bool exposeWhat{false};
    };

    static ExceptionKind classify(const std::exception &ex);
    static const char *kindName(ExceptionKind kind);

    HttpResponsePtr makeErrorResponse(int status,
                                      const std::string &error,
                                      const std::string *detail) const;
    void handle(const std::exception &ex,
                const HttpRequestPtr &req,
                std::function<void(const HttpResponsePtr &)> &&callback);

    bool enabled_{true};
    int dbExceptionStatus_{503};
    std::string dbExceptionError_{"service_unavailable"};
    int badRequestStatus_{400};
    std::string badRequestError_{"bad_request"};
    std::string internalError_{"internal_error"};
    bool exposeWhatForBadRequest_{false};
    bool includeStatusField_{true};
    std::vector<Mapping> mappings_;
};
}  // namespace plugin
}  // namespace drogon
