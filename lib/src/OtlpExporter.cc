#include <drogon/HttpAppFramework.h>
#include <drogon/HttpClient.h>
#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/plugins/OtlpExporter.h>
#include <drogon/plugins/PromExporter.h>
#include <drogon/plugins/Tracing.h>
#include <drogon/utils/Utilities.h>
#include <drogon/utils/monitoring/Counter.h>
#include <drogon/utils/monitoring/Gauge.h>
#include <drogon/utils/monitoring/Histogram.h>
#include <algorithm>
#include <chrono>

using namespace drogon;
using namespace drogon::plugin;

namespace
{
int severityNumberForLevel(ultrantor::Logger::LogLevel level,
                           const char *&text)
{
    switch (level)
    {
        case ultrantor::Logger::kTrace:
            text = "TRACE";
            return 1;
        case ultrantor::Logger::kDebug:
            text = "DEBUG";
            return 5;
        case ultrantor::Logger::kInfo:
            text = "INFO";
            return 9;
        case ultrantor::Logger::kWarn:
            text = "WARN";
            return 13;
        case ultrantor::Logger::kError:
            text = "ERROR";
            return 17;
        case ultrantor::Logger::kFatal:
            text = "FATAL";
            return 21;
        default:
            text = "INFO";
            return 9;
    }
}

int severityFromName(const std::string &name)
{
    std::string lower = name;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return tolower(c); });
    if (lower == "trace")
        return 1;
    if (lower == "debug")
        return 5;
    if (lower == "info")
        return 9;
    if (lower == "warn" || lower == "warning")
        return 13;
    if (lower == "error")
        return 17;
    if (lower == "fatal")
        return 21;
    return -1;
}

std::string severityTextForNumber(int number)
{
    if (number <= 4)
        return "TRACE";
    if (number <= 8)
        return "DEBUG";
    if (number <= 12)
        return "INFO";
    if (number <= 16)
        return "WARN";
    if (number <= 20)
        return "ERROR";
    return "FATAL";
}

int64_t nowUnixNano()
{
    return ultrantor::Date::now().microSecondsSinceEpoch() * 1000;
}

double readDouble(const JsonValue &config,
                    const char *key,
                    double fallback,
                    double minValue,
                    double maxValue)
{
    if (!config.isMember(key))
        return fallback;
    const auto &v = config[key];
    if (!v.isNumeric())
    {
        LOG_ERROR << "OtlpExporter: config '" << key
                  << "' must be a number; using default " << fallback;
        return fallback;
    }
    double value = v.asDouble();
    if (!(value >= minValue && value <= maxValue))
    {
        LOG_ERROR << "OtlpExporter: config '" << key << "'=" << value
                  << " out of range [" << minValue << "," << maxValue
                  << "]; using default " << fallback;
        return fallback;
    }
    return value;
}

size_t readSize(const JsonValue &config,
                const char *key,
                size_t fallback,
                size_t minValue,
                size_t maxValue)
{
    if (!config.isMember(key))
        return fallback;
    const auto &v = config[key];
    if (!v.isIntegral() && !v.isUInt())
    {
        LOG_ERROR << "OtlpExporter: config '" << key
                  << "' must be an integer; using default " << fallback;
        return fallback;
    }
    const auto value = v.asUInt64();
    if (value < minValue || value > maxValue)
    {
        LOG_ERROR << "OtlpExporter: config '" << key << "'=" << value
                  << " out of range; using default " << fallback;
        return fallback;
    }
    return static_cast<size_t>(value);
}

bool readBool(const JsonValue &config, const char *key, bool fallback)
{
    if (!config.isMember(key))
        return fallback;
    const auto &v = config[key];
    if (!v.isBool())
    {
        LOG_ERROR << "OtlpExporter: config '" << key
                  << "' must be a bool; using default " << fallback;
        return fallback;
    }
    return v.asBool();
}

std::string readString(const JsonValue &config,
                       const char *key,
                       const std::string &fallback)
{
    if (!config.isMember(key))
        return fallback;
    const auto &v = config[key];
    if (!v.isString())
    {
        LOG_ERROR << "OtlpExporter: config '" << key
                  << "' must be a string; using default";
        return fallback;
    }
    return v.asString();
}

JsonValue stringAttribute(const std::string &key, const std::string &value)
{
    JsonValue attr(JsonValue::Type::Object);
    attr["key"] = key;
    JsonValue val(JsonValue::Type::Object);
    val["stringValue"] = value;
    attr["value"] = std::move(val);
    return attr;
}

JsonValue labelsToAttributes(
    const std::vector<std::pair<std::string, std::string>> &labels)
{
    JsonValue attrs(JsonValue::Type::Array);
    for (const auto &label : labels)
        attrs.append(stringAttribute(label.first, label.second));
    return attrs;
}
JsonValue toOtlpValue(const JsonValue &v)
{
    JsonValue val(JsonValue::Type::Object);
    switch (v.type())
    {
        case JsonValue::Type::Int:
            val["intValue"] = std::to_string(v.asInt64());
            break;
        case JsonValue::Type::UInt:
            val["intValue"] = std::to_string(v.asUInt64());
            break;
        case JsonValue::Type::Double:
            val["doubleValue"] = v.asDouble();
            break;
        case JsonValue::Type::Bool:
            val["boolValue"] = v.asBool();
            break;
        case JsonValue::Type::String:
            val["stringValue"] = v.asString();
            break;
        default:
        {
            val["stringValue"] = v.toJsonString();
            break;
        }
    }
    return val;
}

std::string serializeJson(const JsonValue &root, std::size_t reserveHint = 0)
{
    if (reserveHint == 0)
    {
        return root.toJsonString();
    }
    std::string out;
    out.reserve(reserveHint);
    root.writeToString(out);
    return out;
}

double retryDelaySeconds(double base, int attempt)
{
    double delay = base;
    for (int i = 0; i < attempt; ++i)
        delay = std::min(60.0, delay * 2.0);
    return std::min(60.0, delay);
}
}

OtlpExporter::~OtlpExporter()
{
    shutdown();
}

void OtlpExporter::signalCompletion(const CompletionPtr &completion)
{
    {
        std::lock_guard<std::mutex> lock(completion->mutex);
        completion->done = true;
    }
    completion->cv.notify_all();
}

void OtlpExporter::shutdown()
{
    stopping_.store(true, std::memory_order_release);
    queueCv_.notify_all();
    if (flusherThread_.joinable())
        flusherThread_.join();
    LOG_TRACE << "OtlpExporter plugin is shutdown!";
}

void OtlpExporter::initAndStart(const JsonValue &config)
{
    endpoint_ = readString(config, "endpoint", "http://127.0.0.1:4318");
    while (!endpoint_.empty() && endpoint_.back() == '/')
        endpoint_.pop_back();
    serviceName_ = readString(config, "service_name", "drogon-app");
    serviceVersion_ = readString(config, "service_version", "");
    // Default false: see the logsEnabled_ note in OtlpExporter.h —
    // records only arrive via explicit logRecord()/logMessage() calls.
    logsEnabled_ = readBool(config, "enable_logs", false);
    const int minSeverity =
        severityFromName(readString(config, "log_level", "info"));
    minSeverityNumber_ = minSeverity < 0 ? 9 : minSeverity;
    maxQueueSize_ = readSize(config, "max_queue_size", 10000, 16, 1000000);
    maxBatchSize_ = readSize(config, "max_batch_size", 512, 1, 1000000);
    if (maxBatchSize_ > maxQueueSize_)
        maxBatchSize_ = maxQueueSize_;
    flushIntervalSeconds_ =
        readDouble(config, "flush_interval_seconds", 5.0, 0.1, 3600.0);
    metricsEnabled_ = readBool(config, "metrics_enabled", false);
    metricsIntervalSeconds_ =
        readDouble(config, "metrics_interval_seconds", 30.0, 1.0, 86400.0);
    tracesEnabled_ = readBool(config, "enable_traces", false);
    tracesIntervalSeconds_ = readDouble(config,
                                        "traces_interval_seconds",
                                        flushIntervalSeconds_,
                                        0.1,
                                        3600.0);
    timeoutSeconds_ = readDouble(config, "timeout_seconds", 5.0, 0.01, 60.0);
    {
        const auto retries =
            readSize(config, "max_retries", 1, 0, 5);
        maxRetries_ = static_cast<int>(retries);
    }
    retryBackoffSeconds_ =
        readDouble(config, "retry_backoff_seconds", 1.0, 0.01, 60.0);
    gzipEnabled_ = readBool(config, "gzip", false);
    validateCert_ = readBool(config, "validate_cert", true);

    if (config.isMember("resource_attributes") &&
        config["resource_attributes"].isObject())
    {
        for (const auto &key : config["resource_attributes"].getMemberNames())
        {
            const auto &v = config["resource_attributes"][key];
            if (v.isString())
                resourceAttributes_.emplace_back(key, v.asString());
            else
                LOG_ERROR << "OtlpExporter: resource_attributes['" << key
                          << "'] must be a string; ignored";
        }
    }
    if (config.isMember("headers") && config["headers"].isObject())
    {
        for (const auto &key : config["headers"].getMemberNames())
        {
            const auto &v = config["headers"][key];
            if (v.isString())
                httpHeaders_.emplace_back(key, v.asString());
            else
                LOG_ERROR << "OtlpExporter: headers['" << key
                          << "'] must be a string; ignored";
        }
    }

    scheduleCollectorConfig(config);

    const bool endpointOk =
        endpoint_.compare(0, 7, "http://") == 0 ||
        endpoint_.compare(0, 8, "https://") == 0;
    active_ = endpointOk &&
              (logsEnabled_ || metricsEnabled_ || tracesEnabled_);
    if (active_ && tracesEnabled_ && !utils::spanRecordingEnabled())
    {
        LOG_ERROR << "OtlpExporter: enable_traces is set but span "
                     "recording is off; set \"record_spans\": true "
                     "on the drogon::plugin::Tracing plugin config "
                     "(no spans will be exported until then)";
    }
    if (!endpointOk)
    {
        LOG_ERROR << "OtlpExporter: endpoint '" << endpoint_
                  << "' must start with http:// or https://; "
                     "exporter inactive";
    }
    if (active_)
    {
        stopping_.store(false, std::memory_order_release);
        flusherThread_ = std::thread([this]() { flusherLoop(); });
    }
    LOG_TRACE << "OtlpExporter: endpoint=" << endpoint_
              << " service=" << serviceName_
              << " active=" << active_ << " logs=" << logsEnabled_
              << " metrics=" << metricsEnabled_
              << " traces=" << tracesEnabled_;
}

void OtlpExporter::scheduleCollectorConfig(const JsonValue &config)
{
    if (!config.isMember("collectors"))
        return;
    const auto &collectors = config["collectors"];
    if (!collectors.isArray())
    {
        LOG_ERROR << "OtlpExporter: collectors must be an array!";
        return;
    }
    for (const auto &collector : collectors)
    {
        if (!collector.isObject())
        {
            LOG_ERROR << "OtlpExporter: collector must be an object!";
            continue;
        }
        const auto name = collector.get("name", "").asString();
        const auto type = collector.get("type", "").asString();
        const auto help = collector.get("help", "").asString();
        std::vector<std::string> labelNames;
        if (collector.isMember("labels"))
        {
            if (!collector["labels"].isArray())
            {
                LOG_ERROR << "OtlpExporter: labels must be an array!";
                continue;
            }
            for (const auto &label : collector["labels"])
            {
                if (label.isString())
                    labelNames.push_back(label.asString());
                else
                    LOG_ERROR << "OtlpExporter: label name must be a string!";
            }
        }
        if (name.empty())
        {
            LOG_ERROR << "OtlpExporter: collector name must not be empty!";
            continue;
        }
        std::shared_ptr<monitoring::CollectorBase> created;
        if (type == "counter")
            created = std::make_shared<monitoring::Collector<monitoring::Counter>>(
                name, help, labelNames);
        else if (type == "gauge")
            created = std::make_shared<monitoring::Collector<monitoring::Gauge>>(
                name, help, labelNames);
        else if (type == "histogram")
            created =
                std::make_shared<monitoring::Collector<monitoring::Histogram>>(
                    name, help, labelNames);
        else
        {
            LOG_ERROR << "OtlpExporter: unknown collector type: " << type;
            continue;
        }
        try
        {
            registerCollector(created);
        }
        catch (const std::exception &e)
        {
            LOG_ERROR << "OtlpExporter: " << e.what();
        }
    }
}

void OtlpExporter::registerCollector(
    const std::shared_ptr<monitoring::CollectorBase> &collector)
{
    std::lock_guard<std::mutex> guard(collectorsMutex_);
    if (collectors_.find(collector->name()) != collectors_.end())
    {
        throw std::runtime_error("The collector named " + collector->name() +
                                 " has been registered!");
    }
    collectors_.insert(std::make_pair(collector->name(), collector));
}

std::shared_ptr<monitoring::CollectorBase> OtlpExporter::getCollector(
    const std::string &name) const
{
    std::lock_guard<std::mutex> guard(collectorsMutex_);
    const auto iter = collectors_.find(name);
    if (iter != collectors_.end())
        return iter->second;
    throw std::runtime_error("Can't find the collector named " + name);
}

size_t OtlpExporter::pendingLogRecords()
{
    std::lock_guard<std::mutex> guard(queueMutex_);
    return queue_.size();
}

size_t OtlpExporter::droppedTraces() const
{
    return utils::droppedFinishedSpans();
}

size_t OtlpExporter::pendingTraces()
{
    return utils::pendingFinishedSpans();
}

void OtlpExporter::logRecord(int severityNumber,
                             std::string severityText,
                             std::string body,
                             std::vector<std::pair<std::string, JsonValue>>
                                 attributes)
{
    if (!active_ || !logsEnabled_)
    {
        droppedLogs_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (severityNumber < minSeverityNumber_)
        return;
    LogRecord record;
    record.severityNumber = severityNumber;
    record.severityText = severityText.empty()
                              ? severityTextForNumber(severityNumber)
                              : std::move(severityText);
    record.body = std::move(body);
    record.attributes = std::move(attributes);
    record.timeUnixNano = nowUnixNano();
    if (const auto *ctx = utils::getCurrentTraceContext())
    {
        if (ctx->isValid())
        {
            record.traceIdHex = utils::binaryStringToHex(ctx->traceId.data(),
                                                         ctx->traceId.size(),
                                                         true);
            record.spanIdHex = utils::binaryStringToHex(ctx->spanId.data(),
                                                        ctx->spanId.size(),
                                                        true);
        }
    }
    bool notify = false;
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        if (queue_.size() >= maxQueueSize_)
        {
            queue_.pop_front();
            droppedLogs_.fetch_add(1, std::memory_order_relaxed);
        }
        queue_.push_back(std::move(record));
        notify = queue_.size() >= maxBatchSize_;
    }
    if (notify)
        queueCv_.notify_one();
}

void OtlpExporter::logMessage(ultrantor::Logger::LogLevel level,
                              std::string body)
{
    const char *text = nullptr;
    const int number = severityNumberForLevel(level, text);
    logRecord(number, text != nullptr ? text : "INFO", std::move(body));
}

JsonValue OtlpExporter::resourceJson() const
{
    JsonValue attrs(JsonValue::Type::Array);
    attrs.append(stringAttribute("telemetry.sdk.language", "cpp"));
    attrs.append(stringAttribute("telemetry.sdk.name", "drogon"));
    attrs.append(stringAttribute("service.name", serviceName_));
    if (!serviceVersion_.empty())
        attrs.append(stringAttribute("service.version", serviceVersion_));
    for (const auto &kv : resourceAttributes_)
        attrs.append(stringAttribute(kv.first, kv.second));
    JsonValue resource(JsonValue::Type::Object);
    resource["attributes"] = std::move(attrs);
    return resource;
}

std::string OtlpExporter::buildLogsPayload(
    const std::vector<LogRecord> &batch)
{
    JsonValue records(JsonValue::Type::Array);
    const std::string observed = std::to_string(nowUnixNano());
    for (const auto &record : batch)
    {
        JsonValue rec(JsonValue::Type::Object);
        rec["timeUnixNano"] = std::to_string(record.timeUnixNano);
        rec["observedTimeUnixNano"] = observed;
        rec["severityNumber"] = record.severityNumber;
        rec["severityText"] = record.severityText;
        JsonValue body(JsonValue::Type::Object);
        body["stringValue"] = record.body;
        rec["body"] = std::move(body);
        JsonValue attrs(JsonValue::Type::Array);
        for (const auto &attr : record.attributes)
        {
            if (attr.second.isNull())
                continue;
            JsonValue entry(JsonValue::Type::Object);
            entry["key"] = attr.first;
            entry["value"] = toOtlpValue(attr.second);
            attrs.append(std::move(entry));
        }
        rec["attributes"] = std::move(attrs);
        if (!record.traceIdHex.empty())
            rec["traceId"] = record.traceIdHex;
        if (!record.spanIdHex.empty())
            rec["spanId"] = record.spanIdHex;
        records.append(std::move(rec));
    }
    JsonValue scope(JsonValue::Type::Object);
    JsonValue scopeObj(JsonValue::Type::Object);
    scopeObj["name"] = "drogon.otlp-exporter";
    scope["scope"] = std::move(scopeObj);
    scope["logRecords"] = std::move(records);
    JsonValue resourceLogs(JsonValue::Type::Object);
    resourceLogs["resource"] = resourceJson();
    JsonValue scopes(JsonValue::Type::Array);
    scopes.append(std::move(scope));
    resourceLogs["scopeLogs"] = std::move(scopes);
    JsonValue root(JsonValue::Type::Object);
    JsonValue entries(JsonValue::Type::Array);
    entries.append(std::move(resourceLogs));
    root["resourceLogs"] = std::move(entries);
    std::size_t estimate = 512;
    for (const auto &record : batch)
    {
        estimate += 200 + record.body.size() + record.severityText.size() +
                    record.traceIdHex.size() + record.spanIdHex.size();
        for (const auto &attr : record.attributes)
        {
            estimate += attr.first.size() + 32 +
                        (attr.second.isString()
                             ? attr.second.asStringView().size()
                             : 0);
        }
    }
    return serializeJson(root, estimate);
}

std::string OtlpExporter::buildMetricsPayload()
{
    std::vector<std::shared_ptr<monitoring::CollectorBase>> collectors;
    {
        std::lock_guard<std::mutex> guard(collectorsMutex_);
        collectors.reserve(collectors_.size());
        for (const auto &kv : collectors_)
            collectors.push_back(kv.second);
    }
    if (collectors.empty())
    {
        if (auto *prom = app().getPlugin<PromExporter>())
            collectors = prom->collectors();
    }
    const std::string nowNano = std::to_string(nowUnixNano());
    JsonValue metrics(JsonValue::Type::Array);
    for (const auto &collector : collectors)
    {
        const std::string type(collector->type());
        const auto groups = collector->collect();
        JsonValue metric(JsonValue::Type::Object);
        metric["name"] = collector->name();
        metric["description"] = collector->help();
        metric["unit"] = "";
        if (type == "counter" || type == "gauge")
        {
            JsonValue points(JsonValue::Type::Array);
            for (const auto &group : groups)
            {
                for (const auto &sample : group.samples)
                {
                    auto labels = group.metric ? group.metric->labels()
                                               : std::vector<
                                                     std::pair<std::string,
                                                               std::string>>{};
                    labels.insert(labels.end(),
                                  sample.exLabels.begin(),
                                  sample.exLabels.end());
                    JsonValue point(JsonValue::Type::Object);
                    point["attributes"] = labelsToAttributes(labels);
                    point["timeUnixNano"] =
                        sample.timestamp.microSecondsSinceEpoch() > 0
                            ? std::to_string(
                                  sample.timestamp.microSecondsSinceEpoch() *
                                  1000)
                            : nowNano;
                    point["asDouble"] = sample.value;
                    points.append(std::move(point));
                }
            }
            if (type == "counter")
            {
                JsonValue sum(JsonValue::Type::Object);
                sum["dataPoints"] = std::move(points);
                sum["aggregationTemporality"] = 2;
                sum["isMonotonic"] = true;
                metric["sum"] = std::move(sum);
            }
            else
            {
                JsonValue gauge(JsonValue::Type::Object);
                gauge["dataPoints"] = std::move(points);
                metric["gauge"] = std::move(gauge);
            }
            metrics.append(std::move(metric));
        }
        else if (type == "histogram")
        {
            JsonValue points(JsonValue::Type::Array);
            for (const auto &group : groups)
            {
                std::vector<std::pair<double, uint64_t>> cumulative;
                bool haveInf = false;
                uint64_t infCount = 0;
                double sumValue = 0;
                uint64_t countValue = 0;
                bool haveSum = false;
                bool haveCount = false;
                for (const auto &sample : group.samples)
                {
                    if (sample.name.size() >= 7 &&
                        sample.name.compare(sample.name.size() - 7, 7,
                                            "_bucket") == 0)
                    {
                        std::string le;
                        for (const auto &label : sample.exLabels)
                        {
                            if (label.first == "le")
                                le = label.second;
                        }
                        const auto cnt = sample.value <= 0
                                             ? 0
                                             : static_cast<uint64_t>(
                                                   sample.value);
                        if (le == "+Inf")
                        {
                            haveInf = true;
                            infCount = cnt;
                        }
                        else
                        {
                            try
                            {
                                cumulative.emplace_back(std::stod(le), cnt);
                            }
                            catch (...)
                            {
                            }
                        }
                    }
                    else if (sample.name.size() >= 4 &&
                             sample.name.compare(sample.name.size() - 4, 4,
                                                 "_sum") == 0)
                    {
                        sumValue = sample.value;
                        haveSum = true;
                    }
                    else if (sample.name.size() >= 6 &&
                             sample.name.compare(sample.name.size() - 6, 6,
                                                 "_count") == 0)
                    {
                        countValue = sample.value <= 0
                                         ? 0
                                         : static_cast<uint64_t>(sample.value);
                        haveCount = true;
                    }
                }
                std::sort(cumulative.begin(), cumulative.end(),
                          [](const auto &a, const auto &b) {
                              return a.first < b.first;
                          });
                JsonValue bounds(JsonValue::Type::Array);
                JsonValue bucketCounts(JsonValue::Type::Array);
                uint64_t prev = 0;
                for (const auto &entry : cumulative)
                {
                    bounds.append(entry.first);
                    bucketCounts.append(
                        std::to_string(entry.second >= prev
                                           ? entry.second - prev
                                           : 0));
                    prev = entry.second;
                }
                const uint64_t total = haveCount ? countValue
                                                 : (haveInf ? infCount : prev);
                bucketCounts.append(
                    std::to_string(haveInf && infCount >= prev
                                       ? infCount - prev
                                       : (total >= prev ? total - prev : 0)));
                auto labels = group.metric ? group.metric->labels()
                                           : std::vector<std::pair<
                                                 std::string, std::string>>{};
                JsonValue point(JsonValue::Type::Object);
                point["attributes"] = labelsToAttributes(labels);
                point["timeUnixNano"] = nowNano;
                point["count"] = std::to_string(total);
                point["sum"] = haveSum ? sumValue : 0.0;
                point["bucketCounts"] = std::move(bucketCounts);
                point["explicitBounds"] = std::move(bounds);
                points.append(std::move(point));
            }
            JsonValue histogram(JsonValue::Type::Object);
            histogram["dataPoints"] = std::move(points);
            histogram["aggregationTemporality"] = 2;
            metric["histogram"] = std::move(histogram);
            metrics.append(std::move(metric));
        }
        else
        {
            LOG_WARN << "OtlpExporter: skipping collector '"
                     << collector->name() << "' with unknown type '" << type
                     << "'";
        }
    }
    if (metrics.empty())
        return std::string();
    JsonValue scope(JsonValue::Type::Object);
    JsonValue scopeObj(JsonValue::Type::Object);
    scopeObj["name"] = "drogon.otlp-exporter";
    scope["scope"] = std::move(scopeObj);
    scope["metrics"] = std::move(metrics);
    JsonValue resourceMetrics(JsonValue::Type::Object);
    resourceMetrics["resource"] = resourceJson();
    JsonValue scopes(JsonValue::Type::Array);
    scopes.append(std::move(scope));
    resourceMetrics["scopeMetrics"] = std::move(scopes);
    JsonValue root(JsonValue::Type::Object);
    JsonValue entries(JsonValue::Type::Array);
    entries.append(std::move(resourceMetrics));
    root["resourceMetrics"] = std::move(entries);
    return serializeJson(root, 16384 + collectors.size() * 1024);
}

std::string OtlpExporter::buildTracesPayload(
    const std::vector<utils::SpanRecord> &batch)
{
    const auto hexOf = [](const auto &bytes) {
        return utils::binaryStringToHex(bytes.data(), bytes.size(), true);
    };
    JsonValue spans(JsonValue::Type::Array);
    for (const auto &record : batch)
    {
        utils::TraceContext ids;
        ids.traceId = record.traceId;
        ids.spanId = record.spanId;
        if (!ids.isValid())
            continue;
        JsonValue span(JsonValue::Type::Object);
        span["traceId"] = hexOf(record.traceId);
        span["spanId"] = hexOf(record.spanId);
        if (record.hasParent)
            span["parentSpanId"] = hexOf(record.parentSpanId);
        span["name"] = record.name;
        span["kind"] = static_cast<int>(record.kind);
        span["startTimeUnixNano"] = std::to_string(record.startUnixNano);
        span["endTimeUnixNano"] = std::to_string(record.endUnixNano);
        JsonValue attrs(JsonValue::Type::Array);
        if (!record.httpMethod.empty())
            attrs.append(
                stringAttribute("http.method", record.httpMethod));
        if (!record.route.empty())
            attrs.append(stringAttribute("http.route", record.route));
        if (record.httpStatus != 0)
        {
            JsonValue entry(JsonValue::Type::Object);
            entry["key"] = "http.status_code";
            JsonValue val(JsonValue::Type::Object);
            val["intValue"] = std::to_string(record.httpStatus);
            entry["value"] = std::move(val);
            attrs.append(std::move(entry));
        }
        span["attributes"] = std::move(attrs);
        spans.append(std::move(span));
    }
    if (spans.empty())
        return std::string();
    JsonValue scope(JsonValue::Type::Object);
    JsonValue scopeObj(JsonValue::Type::Object);
    scopeObj["name"] = "drogon.tracing";
    scope["scope"] = std::move(scopeObj);
    scope["spans"] = std::move(spans);
    JsonValue resourceSpans(JsonValue::Type::Object);
    resourceSpans["resource"] = resourceJson();
    JsonValue scopes(JsonValue::Type::Array);
    scopes.append(std::move(scope));
    resourceSpans["scopeSpans"] = std::move(scopes);
    JsonValue root(JsonValue::Type::Object);
    JsonValue entries(JsonValue::Type::Array);
    entries.append(std::move(resourceSpans));
    root["resourceSpans"] = std::move(entries);
    return serializeJson(root, 512 + batch.size() * 256);
}

void OtlpExporter::flusherLoop()
{
    using clock = std::chrono::steady_clock;
    auto lastFlush = clock::now();
    auto nextMetrics =
        lastFlush +
        std::chrono::duration_cast<clock::duration>(
            std::chrono::duration<double>(metricsIntervalSeconds_));
    auto nextTraces =
        lastFlush +
        std::chrono::duration_cast<clock::duration>(
            std::chrono::duration<double>(tracesIntervalSeconds_));
    auto lastWake = lastFlush;
    while (!stopping_.load(std::memory_order_acquire))
    {
        std::vector<LogRecord> batch;
        bool dueMetrics = false;
        bool dueTraces = false;
        {
            std::unique_lock<std::mutex> lock(queueMutex_);
            auto deadline = lastWake +
                            std::chrono::duration_cast<clock::duration>(
                                std::chrono::duration<double>(
                                    flushIntervalSeconds_));
            if (metricsEnabled_ && nextMetrics < deadline)
                deadline = nextMetrics;
            if (tracesEnabled_ && nextTraces < deadline)
                deadline = nextTraces;
            queueCv_.wait_until(lock, deadline, [this]() {
                return stopping_.load(std::memory_order_acquire) ||
                       queue_.size() >= maxBatchSize_;
            });
            if (stopping_.load(std::memory_order_acquire))
                break;
            const auto now = clock::now();
            const bool sizeDue = queue_.size() >= maxBatchSize_;
            const bool timeDue =
                now - lastFlush >=
                std::chrono::duration_cast<clock::duration>(
                    std::chrono::duration<double>(flushIntervalSeconds_));
            if (!queue_.empty() && (sizeDue || timeDue))
            {
                const size_t take =
                    std::min(maxBatchSize_, queue_.size());
                batch.reserve(take);
                for (size_t i = 0; i < take; ++i)
                {
                    batch.push_back(std::move(queue_.front()));
                    queue_.pop_front();
                }
            }
            dueMetrics = metricsEnabled_ && now >= nextMetrics;
            dueTraces = tracesEnabled_ && now >= nextTraces;
        }
        if (!batch.empty())
        {
            auto completion = std::make_shared<Completion>();
            postBatch("/v1/logs", buildLogsPayload(batch), completion);
            lastFlush = clock::now();
        }
        if (dueMetrics)
        {
            auto payload = buildMetricsPayload();
            if (!payload.empty())
            {
                auto completion = std::make_shared<Completion>();
                postBatch("/v1/metrics", std::move(payload), completion);
            }
            nextMetrics = clock::now() +
                          std::chrono::duration_cast<clock::duration>(
                              std::chrono::duration<double>(
                                  metricsIntervalSeconds_));
        }
        if (dueTraces)
        {
            std::vector<utils::SpanRecord> spans;
            utils::drainFinishedSpans(maxBatchSize_, spans);
            if (!spans.empty())
            {
                auto payload = buildTracesPayload(spans);
                if (!payload.empty())
                {
                    auto completion = std::make_shared<Completion>();
                    postBatch("/v1/traces", std::move(payload), completion);
                }
            }
            const double delay =
                utils::pendingFinishedSpans() >= maxBatchSize_
                    ? 0.0
                    : tracesIntervalSeconds_;
            nextTraces = clock::now() +
                         std::chrono::duration_cast<clock::duration>(
                             std::chrono::duration<double>(delay));
        }
        lastWake = clock::now();
    }
}

void OtlpExporter::postBatch(const std::string &path,
                             std::string body,
                             const CompletionPtr &completion)
{
    bool gzipped = false;
    if (gzipEnabled_)
    {
        body = utils::gzipCompress(body.data(), body.size());
        gzipped = true;
    }
    auto *loop = app().getLoop();
    std::weak_ptr<OtlpExporter> weakPtr = weak_from_this();
    loop->runInLoop(
        [weakPtr,
         path,
         body = std::make_shared<const std::string>(std::move(body)),
         gzipped,
         completion]() mutable {
            if (auto self = weakPtr.lock())
            {
                self->postOnLoop(path, std::move(body), gzipped, 0, completion);
            }
            else
            {
                OtlpExporter::signalCompletion(completion);
            }
        });
    double budget = 10.0;
    for (int i = 0; i <= maxRetries_; ++i)
    {
        budget += timeoutSeconds_ + 1.0;
        budget += retryDelaySeconds(retryBackoffSeconds_, i);
    }
    const auto waitStart = std::chrono::steady_clock::now();
    const auto hardDeadline =
        waitStart +
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>(budget));
    const auto shutdownGrace = waitStart +
                               std::chrono::duration_cast<
                                   std::chrono::steady_clock::duration>(
                                   std::chrono::duration<double>(
                                       timeoutSeconds_ + 2.0));
    std::unique_lock<std::mutex> lock(completion->mutex);
    while (!completion->done)
    {
        if (completion->cv.wait_for(lock, std::chrono::milliseconds(200)) ==
                std::cv_status::timeout &&
            (std::chrono::steady_clock::now() > hardDeadline ||
             (stopping_.load(std::memory_order_acquire) &&
              std::chrono::steady_clock::now() > shutdownGrace)))
        {
            LOG_ERROR << "OtlpExporter: abandoning batch for " << path
                      << " (no completion before deadline; loop stopped?)";
            break;
        }
    }
}

void OtlpExporter::postOnLoop(std::string path,
                              std::shared_ptr<const std::string> body,
                              bool gzipped,
                              int attempt,
                              CompletionPtr completion)
{
    if (!httpClient_)
    {
        httpClient_ = HttpClient::newHttpClient(endpoint_,
                                                app().getLoop(),
                                                validateCert_);
        for (const auto &kv : httpHeaders_)
            httpClient_->addHeader(kv.first, kv.second);
    }
    const std::string retryPath = path;
    auto retryBody = body;
    auto req = HttpRequest::newHttpJsonRequest(JsonValue(JsonValue::Type::Object));
    req->setMethod(Post);
    req->setPath(std::move(path));
    req->setBody(*body);
    if (gzipped)
        req->addHeader("Content-Encoding", "gzip");
    std::weak_ptr<OtlpExporter> weakPtr = weak_from_this();
    httpClient_->sendRequest(
        req,
        [weakPtr, retryPath, bodyForRetry = std::move(retryBody), gzipped,
         attempt, completion](ReqResult result, const HttpResponsePtr &resp) mutable {
            auto self = weakPtr.lock();
            if (!self)
            {
                OtlpExporter::signalCompletion(completion);
                return;
            }
            const int status =
                resp ? static_cast<int>(resp->statusCode()) : 0;
            const bool ok = result == ReqResult::Ok && status >= 200 &&
                            status < 300;
            if (ok)
            {
                OtlpExporter::signalCompletion(completion);
                return;
            }
            const bool httpRetryable = status >= 500;
            const bool transportRetryable =
                result == ReqResult::NetworkFailure ||
                result == ReqResult::Timeout ||
                result == ReqResult::BadServerAddress ||
                result == ReqResult::HandshakeError;
            if ((httpRetryable || transportRetryable) &&
                attempt < self->maxRetries_)
            {
                auto *loop = drogon::app().getLoop();
                const double delay = retryDelaySeconds(
                    self->retryBackoffSeconds_, attempt);
                loop->runAfter(
                    delay,
                    [weakPtr, retryPath, bodyForRetry, gzipped, attempt,
                     completion]() mutable {
                        if (auto s = weakPtr.lock())
                        {
                            s->postOnLoop(std::move(retryPath),
                                          std::move(bodyForRetry),
                                          gzipped,
                                          attempt + 1,
                                          completion);
                        }
                        else
                        {
                            OtlpExporter::signalCompletion(completion);
                        }
                    });
                return;
            }
            self->failedBatches_.fetch_add(1, std::memory_order_relaxed);
            LOG_ERROR << "OtlpExporter: export to " << self->endpoint_
                      << " failed (result="
                      << static_cast<int>(result) << ", status=" << status
                      << "); batch dropped";
            OtlpExporter::signalCompletion(completion);
        },
        timeoutSeconds_);
}
