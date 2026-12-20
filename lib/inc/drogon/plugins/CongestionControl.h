#pragma once

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/drogon_callbacks.h>
#include <drogon/plugins/Plugin.h>
#include <drogon/utils/monitoring/Collector.h>
#include <drogon/utils/monitoring/Counter.h>
#include <drogon/utils/monitoring/Gauge.h>
#include <drogon/utils/monitoring/Registry.h>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace drogon
{
namespace plugin
{
class DROGON_EXPORT CongestionControl
    : public drogon::Plugin<CongestionControl>,
      public std::enable_shared_from_this<CongestionControl>
{
  public:
    CongestionControl()
    {
    }

    ~CongestionControl() override = default;

    void initAndStart(const JsonValue &config) override;
    void shutdown() override;
    void setEnabled(bool enabled);
    bool enabled() const;
    double currentLimit() const;
    std::size_t admissionLimit() const;
    std::int64_t inflightCount() const;
    double shortRttMs() const;
    double longRttMs() const;
    std::uint64_t admittedCount() const
    {
        return admittedCount_.load();
    }
    std::uint64_t rejectedCount() const
    {
        return rejectedCount_.load();
    }
    void registerMetrics(
        const std::shared_ptr<monitoring::Registry> &registry);

  private:
    struct AdmissionToken
    {
        std::atomic<bool> released{false};
        std::chrono::steady_clock::time_point admittedAt;
        // RAII backstop for the in-flight counter. The token is owned
        // by the request attributes; if the request is destroyed before
        // the pre-sending advice runs (e.g. the client disconnects
        // mid-request and no response is ever sent), releaseToken()
        // never fires and the counter would leak forever, eventually
        // rejecting every request. The destructor and releaseToken()
        // race on `released`, so the counter is decremented exactly
        // once. `owner` is weak so a token outliving its plugin is a
        // no-op.
        std::weak_ptr<CongestionControl> owner;
        ~AdmissionToken()
        {
            if (released.exchange(true))
                return;
            if (auto ownerPtr = owner.lock())
                ownerPtr->tokenDestroyed();
        }
    };

    static const char *tokenAttributeKey()
    {
        return "drogon.congestionControlToken";
    }

    void onPreRouting(const HttpRequestPtr &req,
                      AdviceCallback &&callback,
                      AdviceChainCallback &&chain);
    void onComplete(const HttpRequestPtr &req);
    void releaseToken(const std::shared_ptr<AdmissionToken> &token,
                      bool recordSample);
    // Called from ~AdmissionToken when the token is destroyed without
    // having been released; returns the in-flight count exactly once.
    void tokenDestroyed();
    std::shared_ptr<AdmissionToken> tokenFrom(
        const HttpRequestPtr &req) const;
    void recordSampleLocked(
        double rttMs, std::chrono::steady_clock::time_point now);
    void sweepExpired();
    void ensureSweepScheduled();
    void scheduleSweep();
    bool isExemptPath(const std::string &path) const;
    HttpResponsePtr makeRejection() const;
    void tryRegisterToPromExporter();
    void setInflightGauge();

    std::atomic<bool> enabled_{true};
    std::atomic<double> limitDouble_{100.0};
    std::atomic<std::int64_t> inFlight_{0};
    std::atomic<std::uint64_t> admittedCount_{0};
    std::atomic<std::uint64_t> rejectedCount_{0};
    std::atomic<std::uint64_t> sampleCounter_{0};
    std::atomic<bool> metricsRegistered_{false};
    std::atomic<bool> promLookupDone_{false};
    std::atomic<bool> sweepScheduled_{false};
    double minLimit_{10.0};
    double maxLimit_{10000.0};
    double smoothing_{0.2};
    double longWindowSeconds_{60.0};
    double queueSizeFactor_{1.0};
    int retryAfterSeconds_{1};
    int inflightMaxAgeSeconds_{600};
    std::vector<std::string> exemptPaths_;

    mutable std::mutex mutex_;
    double shortRttMs_{0.0};
    double longRttMs_{0.0};
    bool hasSample_{false};
    std::chrono::steady_clock::time_point lastSampleAt_{};

    mutable std::mutex tokensMutex_;
    std::vector<std::weak_ptr<AdmissionToken>> liveTokens_;

    std::shared_ptr<monitoring::Collector<monitoring::Gauge>>
        limitCollector_;
    std::shared_ptr<monitoring::Collector<monitoring::Gauge>>
        inflightCollector_;
    std::shared_ptr<monitoring::Collector<monitoring::Counter>>
        admittedCollector_;
    std::shared_ptr<monitoring::Collector<monitoring::Counter>>
        rejectedCollector_;
    std::shared_ptr<monitoring::Gauge> limitGauge_;
    std::shared_ptr<monitoring::Gauge> inflightGauge_;
    std::shared_ptr<monitoring::Counter> admittedCounter_;
    std::shared_ptr<monitoring::Counter> rejectedCounter_;
};
}
}
