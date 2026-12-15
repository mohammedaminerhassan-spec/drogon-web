#pragma once

#include <drogon/HttpClient.h>
#include <drogon/plugins/Plugin.h>
#include <drogon/plugins/Tracing.h>
#include <drogon/utils/monitoring/Collector.h>
#include <ultrantor/utils/Date.h>
#include <ultrantor/utils/Logger.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace drogon
{
namespace plugin
{
class DROGON_EXPORT OtlpExporter
    : public drogon::Plugin<OtlpExporter>,
      public std::enable_shared_from_this<OtlpExporter>
{
  public:
    struct LogRecord
    {
        int severityNumber{9};
        std::string severityText{"INFO"};
        std::string body;
        std::vector<std::pair<std::string, JsonValue>> attributes;
        int64_t timeUnixNano{0};
        std::string traceIdHex;
        std::string spanIdHex;
    };

    OtlpExporter() = default;
    ~OtlpExporter() override;

    void initAndStart(const JsonValue &config) override;
    void shutdown() override;
    void logRecord(int severityNumber,
                   std::string severityText,
                   std::string body,
                   std::vector<std::pair<std::string, JsonValue>>
                       attributes = {});
    void logMessage(ultrantor::Logger::LogLevel level, std::string body);
    void registerCollector(
        const std::shared_ptr<monitoring::CollectorBase> &collector);
    std::shared_ptr<monitoring::CollectorBase> getCollector(
        const std::string &name) const;
    size_t droppedLogRecords() const
    {
        return droppedLogs_.load(std::memory_order_relaxed);
    }
    size_t pendingLogRecords();
    size_t failedBatches() const
    {
        return failedBatches_.load(std::memory_order_relaxed);
    }
    size_t droppedTraces() const;
    size_t pendingTraces();

  private:
    struct Completion
    {
        std::mutex mutex;
        std::condition_variable cv;
        bool done{false};
    };
    using CompletionPtr = std::shared_ptr<Completion>;

    void flusherLoop();
    static void signalCompletion(const CompletionPtr &completion);
    void postBatch(const std::string &path,
                   std::string body,
                   const CompletionPtr &completion);
    void postOnLoop(std::string path,
                    std::shared_ptr<const std::string> body,
                    bool gzipped,
                    int attempt,
                    CompletionPtr completion);
    std::string buildLogsPayload(const std::vector<LogRecord> &batch);
    std::string buildMetricsPayload();
    std::string buildTracesPayload(
        const std::vector<utils::SpanRecord> &batch);
    JsonValue resourceJson() const;
    void scheduleCollectorConfig(const JsonValue &config);
    std::string endpoint_;
    std::string serviceName_{"drogon-app"};
    std::string serviceVersion_;
    std::vector<std::pair<std::string, std::string>> resourceAttributes_;
    std::vector<std::pair<std::string, std::string>> httpHeaders_;
    bool logsEnabled_{true};
    int minSeverityNumber_{9};
    size_t maxQueueSize_{10000};
    size_t maxBatchSize_{512};
    double flushIntervalSeconds_{5.0};
    bool metricsEnabled_{false};
    double metricsIntervalSeconds_{30.0};
    bool tracesEnabled_{false};
    double tracesIntervalSeconds_{5.0};
    double timeoutSeconds_{5.0};
    int maxRetries_{1};
    double retryBackoffSeconds_{1.0};
    bool gzipEnabled_{false};
    bool validateCert_{true};
    bool active_{false};
    mutable std::mutex queueMutex_;
    std::condition_variable queueCv_;
    std::deque<LogRecord> queue_;
    std::atomic<bool> stopping_{false};
    std::thread flusherThread_;
    std::atomic<size_t> droppedLogs_{0};
    std::atomic<size_t> failedBatches_{0};
    mutable std::mutex collectorsMutex_;
    std::unordered_map<std::string,
                       std::shared_ptr<monitoring::CollectorBase>>
        collectors_;
    drogon::HttpClientPtr httpClient_;
};
}
}
