#pragma once

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/plugins/Plugin.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace drogon
{
namespace utils
{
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
DROGON_EXPORT bool parseTraceparent(std::string_view traceparent,
                                    TraceContext &out);
DROGON_EXPORT std::string formatTraceparent(const TraceContext &ctx);
DROGON_EXPORT bool makeChildTraceContext(const TraceContext &parent,
                                         TraceContext &child);
DROGON_EXPORT bool makeRootTraceContext(TraceContext &out, bool sampled);
DROGON_EXPORT const TraceContext *getCurrentTraceContext();
DROGON_EXPORT void setCurrentTraceContext(const TraceContext &ctx);
DROGON_EXPORT void clearCurrentTraceContext();
enum class SpanKind : uint8_t
{
    Internal = 1,
    Server = 2,
    Client = 3,
    Producer = 4,
    Consumer = 5,
};
struct SpanRecord
{
    std::array<uint8_t, 16> traceId{};
    std::array<uint8_t, 8> spanId{};
    std::array<uint8_t, 8> parentSpanId{};
    bool hasParent{false};
    SpanKind kind{SpanKind::Internal};
    std::string name;
    int64_t startUnixNano{0};
    int64_t endUnixNano{0};
    bool sampled{false};
    std::string httpMethod;
    std::string route;
    uint16_t httpStatus{0};
};
class DROGON_EXPORT SpanScope
{
  public:
    SpanScope() = default;
    SpanScope(std::string name, SpanKind kind);
    SpanScope(const SpanScope &) = delete;
    SpanScope &operator=(const SpanScope &) = delete;
    SpanScope(SpanScope &&other) noexcept;
    SpanScope &operator=(SpanScope &&other) noexcept;
    ~SpanScope();
    void finish(uint16_t httpStatus = 0);
    bool active() const
    {
        return live_ && !finished_;
    }
    const TraceContext &context() const
    {
        return context_;
    }

  private:
    TraceContext context_{};
    TraceContext parent_{};
    bool hasThreadParent_{false};
    bool live_{false};
    bool finished_{false};
};
DROGON_EXPORT SpanScope recordClientSpanStart(std::string name);
DROGON_EXPORT void finishClientSpan(const TraceContext &ctx,
                                    uint16_t httpStatus = 0);
DROGON_EXPORT size_t drainFinishedSpans(size_t maxN,
                                        std::vector<SpanRecord> &out);
DROGON_EXPORT size_t pendingFinishedSpans();
DROGON_EXPORT size_t droppedFinishedSpans();
DROGON_EXPORT bool spanRecordingEnabled();
DROGON_EXPORT void setSpanRecordingEnabled(bool enabled);
DROGON_EXPORT void setSpanBufferCapacity(size_t capacity);

}

namespace plugin
{
class DROGON_EXPORT Tracing : public drogon::Plugin<Tracing>,
                              public std::enable_shared_from_this<Tracing>
{
  public:
    Tracing()
    {
    }

    void initAndStart(const Json::Value &config) override;
    void shutdown() override;
    static const char *traceContextAttributeKey()
    {
        return "drogon.traceContext";
    }

  private:
    void onRequest(const drogon::HttpRequestPtr &req);
    void onPreSending(const drogon::HttpRequestPtr &req,
                      const drogon::HttpResponsePtr &resp);
    void finishServerSpan(const drogon::HttpRequestPtr &req,
                          const drogon::HttpResponsePtr &resp);
    bool generateRootContext_{true};
    bool rootSampled_{true};
    bool propagateResponse_{true};
    bool propagateBaggage_{true};
    bool recordSpans_{false};
    size_t spanBufferSize_{4096};
};
}
}
