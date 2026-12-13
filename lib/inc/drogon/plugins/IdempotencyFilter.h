#pragma once

#include <drogon/HttpMiddleware.h>
#include <drogon/plugins/Plugin.h>
#include <drogon/exports.h>

#include <chrono>
#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace drogon
{

// Idempotency middleware for unsafe (non-GET/HEAD/OPTIONS) requests
// carrying an Idempotency-Key header — the banking/payment pattern:
// the first request executes and its terminal response (< 500) is
// stored; retries with the same key replay the stored response
// without re-executing the handler.
//
// Semantics:
//   - Missing/empty key: request passes through untouched.
//   - Completed record found: replayed with header
//     "X-Idempotency-Replayed: true". If the request fingerprint
//     (method + path + body hash) differs from the stored one, the
//     key was reused for a different operation: 422.
//   - In-flight duplicate: waits (bounded by
//     `inFlightWaitTimeout`) for the leader to finish, then
//     replays; on timeout it fails with 409 rather than executing
//     twice.
//   - Leader failure (exception or >= 500 response): the
//     reservation is released so a genuine retry can re-execute.
//   - Bodies larger than `maxStoredBodyBytes` are not stored; the
//     reservation is released instead (duplicates may re-execute).
//
// Backends: in-memory LRU by default. Set `redisClientName` to use
// a Redis client (drogon::app().getRedisClient(name)) so completed
// responses and in-flight markers survive restarts and dedupe
// across processes. Configuration is process-wide (drogon creates
// middleware instances via DrObject); call setConfig() at startup —
// the Idempotency plugin below does it from config files.
class DROGON_EXPORT IdempotencyFilter
#if defined(__cpp_impl_coroutine)
    : public HttpCoroMiddleware<IdempotencyFilter>
#else
    : public HttpMiddleware<IdempotencyFilter>
#endif
{
  public:
    struct Config
    {
        bool enabled{true};
        std::string headerName{"Idempotency-Key"};
        // Completed-record lifetime (in-memory LRU TTL / Redis EX).
        std::chrono::seconds ttl{24 * 3600};
        std::size_t maxEntries{10000};
        std::size_t maxStoredBodyBytes{1024 * 1024};
        std::chrono::milliseconds inFlightWaitTimeout{3000};
        // Empty = in-memory store. Otherwise the name of a Redis
        // client configured on the application.
        std::string redisClientName;
    };

    IdempotencyFilter() = default;

#if defined(__cpp_impl_coroutine)
    Task<HttpResponsePtr> invoke(const HttpRequestPtr &req,
                                 MiddlewareNextAwaiter &&next) override;
#else
    void invoke(const HttpRequestPtr &req,
                MiddlewareNextCallback &&nextCb,
                MiddlewareCallback &&mcb) override;
#endif

    static void setConfig(Config config);
    static Config config();

  private:
    static std::shared_ptr<const Config> configSnapshot();
};

namespace plugin
{

// Configuration plugin for IdempotencyFilter. Recognized members:
//   enabled (bool, default true)
//   header_name (string, default "Idempotency-Key")
//   ttl_seconds (number, default 86400)
//   max_entries (number, default 10000)
//   max_stored_body_bytes (number, default 1048576)
//   inflight_wait_timeout_ms (number, default 3000)
//   redis_client (string, default "" = in-memory)
class DROGON_EXPORT Idempotency : public Plugin<Idempotency>
{
  public:
    void initAndStart(const JsonValue &config) override;
};

}  // namespace plugin
}  // namespace drogon
