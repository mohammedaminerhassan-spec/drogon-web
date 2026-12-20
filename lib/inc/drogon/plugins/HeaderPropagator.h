#pragma once

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/plugins/Plugin.h>
#include <drogon/utils/Deadline.h>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace drogon
{
namespace utils
{
using PropagatedHeaders = std::map<std::string, std::string>;
struct PropagatedHeadersSnapshot
{
    PropagatedHeaders headers;
    uint64_t generation{0};
};
DROGON_EXPORT const PropagatedHeaders *getCurrentPropagatedHeaders();
DROGON_EXPORT uint64_t setCurrentPropagatedHeaders(
    const PropagatedHeaders &headers);
DROGON_EXPORT void clearCurrentPropagatedHeaders();
DROGON_EXPORT bool clearCurrentPropagatedHeadersIfGeneration(
    uint64_t generation);
DROGON_EXPORT void injectPropagatedHeaders(const HttpRequestPtr &req);
DROGON_EXPORT std::optional<Deadline> currentDeadline();
DROGON_EXPORT std::optional<Deadline> deadlineFromRequest(
    const HttpRequestPtr &req);

}

namespace plugin
{
/// Propagates configured request headers (plus trace context and
/// deadline) to outbound HTTP client requests made while handling an
/// inbound request, via a thread-local context.
///
/// Lifecycle: the context is installed by the pre-routing advice and
/// removed by the pre-sending advice (matched by a per-request
/// generation counter, so nested/overlapping handling on one thread
/// cannot clear another request's context). The pre-routing advice
/// also clears unconditionally before installing, which bounds any
/// residue to a single request.
///
/// KNOWN LIMITATION (abort window): if an inbound request is aborted
/// before a response is sent (client disconnect), the pre-sending
/// advice never runs and the thread-local context survives until the
/// next request is routed on that same thread. Background tasks
/// (timers, resumed coroutines) executing outbound client calls on
/// that thread in between may therefore see the previous request's
/// propagated headers. The framework exposes no request-abort/
/// connection-close hook, so this cannot be closed plugin-side; the
/// window is bounded to one request per thread and only affects the
/// app-configured propagated header set.
class DROGON_EXPORT HeaderPropagator
    : public drogon::Plugin<HeaderPropagator>,
      public std::enable_shared_from_this<HeaderPropagator>
{
  public:
    HeaderPropagator()
    {
    }

    ~HeaderPropagator() override = default;

    void initAndStart(const JsonValue &config) override;
    void shutdown() override;
    bool enabled() const
    {
        return enabled_;
    }
    const std::vector<std::string> &headerNames() const
    {
        return headerNames_;
    }
    static const char *propagatedHeadersAttributeKey()
    {
        return "drogon.propagatedHeaders";
    }
    static utils::PropagatedHeaders propagatedHeadersFromRequest(
        const HttpRequestPtr &req);
    static std::optional<Deadline> deadlineFromRequest(
        const HttpRequestPtr &req);
    bool propagateDeadline() const
    {
        return propagateDeadline_;
    }
    bool propagateTraceContext() const
    {
        return propagateTraceContext_;
    }

  private:
    void onRequest(const HttpRequestPtr &req);
    void onPreSending(const HttpRequestPtr &req);

    bool enabled_{true};
    bool propagateDeadline_{true};
    bool propagateTraceContext_{true};
    std::vector<std::string> headerNames_;
};
}
}
