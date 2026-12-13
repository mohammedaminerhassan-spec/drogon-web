#pragma once

#include <drogon/HttpClient.h>
#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/JsonValue.h>
#include <drogon/jobs/JobQueue.h>
#include <drogon/plugins/Plugin.h>
#include <drogon/plugins/SqlTimingHook.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace drogon
{
namespace plugin
{
class DROGON_EXPORT DevTools : public Plugin<DevTools>,
                               public std::enable_shared_from_this<DevTools>,
                               public SqlTimingSink
{
  public:
    using AuthCallback =
        std::function<bool(const HttpRequestPtr &req, std::string &reason)>;
    using JobStatsProvider = std::function<JsonValue()>;
    using DeadLetterProvider = std::function<std::vector<JsonValue>()>;
    using DeadLetterRetryCallback =
        std::function<bool(const std::string &jobId, std::string &error)>;

    DevTools() = default;
    ~DevTools() override = default;

    void initAndStart(const JsonValue &config) override;
    void shutdown() override;
    bool enable();

    bool enabled() const
    {
        return enabled_.load(std::memory_order_relaxed);
    }
    const std::string &basePath() const
    {
        return basePath_;
    }

    void setAuthCallback(AuthCallback callback);
    void setJobStatsProvider(JobStatsProvider provider);
    void setDeadLetterProvider(DeadLetterProvider provider);
    void setDeadLetterRetryCallback(DeadLetterRetryCallback callback);

#if defined(__cpp_impl_coroutine)
    void attachJobQueue(const jobs::JobQueuePtr &queue);
#endif
    void record(const SqlTimingSample &sample) override;
    std::vector<SqlTimingSample> sqlSamples() const;

    uint64_t requestCount() const
    {
        return requestCount_.load(std::memory_order_relaxed);
    }
    static constexpr size_t kBucketCount = 9;

  private:
    struct ObservedRoute
    {
        std::string pattern;
        std::string method;
        uint64_t hits{0};
        int64_t lastSeenUnixMs{0};
    };
    struct SqlEntry
    {
        std::string clientName;
        std::string statement;
        double durationMs{0};
        bool ok{false};
        int64_t recordedUnixMs{0};
    };

    bool authorized(const HttpRequestPtr &req, std::string &reason) const;
    void registerRoutes();
    void onPreRouting(const HttpRequestPtr &req);
    void onPostHandling(const HttpRequestPtr &req,
                        const HttpResponsePtr &resp);
    void recordObserved(const HttpRequestPtr &req);

    HttpResponsePtr makeJson(const JsonValue &body, int statusCode) const;
    HttpResponsePtr handleRoutes(const HttpRequestPtr &req);
    HttpResponsePtr handleJobs(const HttpRequestPtr &req);
    HttpResponsePtr handleDeadLetterRetry(const HttpRequestPtr &req);
    HttpResponsePtr handleSql(const HttpRequestPtr &req);
    HttpResponsePtr handleMetrics(const HttpRequestPtr &req);
    std::string exportPrometheus() const;
    JsonValue buildStatsJson() const;
    std::string buildOtlpPayload() const;
    void flushOtlpOnce();
    void startOtlpTimer();
    void stopOtlpTimer();

    static int64_t nowUnixMs();
    static std::string escapePromLabel(std::string_view value);
    double bucketFor(double durationMs) const;

    std::string basePath_{"/__devtools"};
    std::string configToken_;
    std::string configUsername_;
    std::string configPassword_;
    std::string otlpEndpoint_;
    std::string otlpPath_{"/v1/metrics"};
    double otlpIntervalSeconds_{30.0};
    size_t sqlRingSize_{256};

    std::atomic<bool> enabled_{false};
    std::atomic<bool> otlpTimerActive_{false};
    uint64_t otlpTimerId_{0};

    mutable std::mutex authMutex_;
    AuthCallback authCallback_;

    mutable std::mutex providerMutex_;
    JobStatsProvider jobStatsProvider_;
    DeadLetterProvider deadLetterProvider_;
    DeadLetterRetryCallback deadLetterRetry_;

#if defined(__cpp_impl_coroutine)
    mutable std::mutex queueMutex_;
    jobs::JobQueuePtr jobQueue_;
#endif

    mutable std::mutex routesMutex_;
    std::map<std::string, ObservedRoute> observedRoutes_;

    mutable std::mutex sqlMutex_;
    std::deque<SqlEntry> sqlRing_;

    std::atomic<uint64_t> requestCount_{0};
    std::atomic<uint64_t> inFlight_{0};
    std::atomic<uint64_t> status2xx_{0};
    std::atomic<uint64_t> status4xx_{0};
    std::atomic<uint64_t> status5xx_{0};
    std::atomic<uint64_t> statusOther_{0};
    std::atomic<uint64_t> latencyBuckets_[kBucketCount]{};
    std::atomic<uint64_t> latencyCount_{0};
    std::atomic<double> latencySumMs_{0};

    mutable std::mutex otlpClientMutex_;
    HttpClientPtr otlpClient_;
    std::string otlpClientEndpoint_;
};

}
}
