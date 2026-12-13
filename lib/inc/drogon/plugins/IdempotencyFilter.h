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
        std::chrono::seconds ttl{24 * 3600};
        std::size_t maxEntries{10000};
        std::size_t maxStoredBodyBytes{1024 * 1024};
        std::chrono::milliseconds inFlightWaitTimeout{3000};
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
class DROGON_EXPORT Idempotency : public Plugin<Idempotency>
{
  public:
    void initAndStart(const JsonValue &config) override;
};

}
}
