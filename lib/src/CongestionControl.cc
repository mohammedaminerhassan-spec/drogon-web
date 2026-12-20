#include <drogon/plugins/CongestionControl.h>

#include <drogon/HttpAppFramework.h>
#include <drogon/plugins/PromExporter.h>
#include <ultrantor/net/EventLoop.h>
#include <ultrantor/utils/Logger.h>
#include <algorithm>
#include <cmath>
#include <utility>

namespace
{
using drogon::JsonValue;
constexpr double kMinGradient = 0.5;

bool readBool(const JsonValue &config, const char *key, bool fallback)
{
    if (!config.isMember(key))
        return fallback;
    const auto &value = config[key];
    if (!value.isBool())
    {
        LOG_ERROR << "CongestionControl: config '" << key
                  << "' must be a boolean, using "
                  << (fallback ? "true" : "false");
        return fallback;
    }
    return value.asBool();
}
double readDouble(const JsonValue &config,
                  const char *key,
                  double fallback)
{
    if (!config.isMember(key))
        return fallback;
    const auto &value = config[key];
    if (!value.isNumeric())
    {
        LOG_ERROR << "CongestionControl: config '" << key
                  << "' must be a number, using " << fallback;
        return fallback;
    }
    return value.asDouble();
}

bool startsWith(const std::string &value, const std::string &prefix)
{
    return value.size() >= prefix.size() &&
           value.compare(0, prefix.size(), prefix) == 0;
}

bool isHealthPath(const std::string &path)
{
    return path == "/healthz" || path == "/readyz" ||
           startsWith(path, "/healthz/") || startsWith(path, "/readyz/");
}
void decrementClamped(std::atomic<std::int64_t> &counter)
{
    auto current = counter.load(std::memory_order_relaxed);
    while (current > 0 &&
           !counter.compare_exchange_weak(current,
                                          current - 1,
                                          std::memory_order_relaxed,
                                          std::memory_order_relaxed))
    {
    }
}
}

namespace drogon
{
namespace plugin
{

void CongestionControl::setEnabled(bool enabled)
{
    enabled_.store(enabled);
}

bool CongestionControl::enabled() const
{
    return enabled_.load();
}

double CongestionControl::currentLimit() const
{
    return limitDouble_.load();
}

std::size_t CongestionControl::admissionLimit() const
{
    const double limit = limitDouble_.load();
    const auto floored =
        static_cast<std::size_t>(std::floor(limit < 1.0 ? 1.0 : limit));
    const auto floorLimit =
        static_cast<std::size_t>(minLimit_ < 1.0 ? 1.0 : minLimit_);
    return floored < floorLimit ? floorLimit : floored;
}

std::int64_t CongestionControl::inflightCount() const
{
    return inFlight_.load();
}

double CongestionControl::shortRttMs() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return shortRttMs_;
}

double CongestionControl::longRttMs() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return longRttMs_;
}

void CongestionControl::setInflightGauge()
{
    if (inflightGauge_)
        inflightGauge_->set(static_cast<double>(inFlight_.load()));
}

bool CongestionControl::isExemptPath(const std::string &path) const
{
    if (isHealthPath(path))
        return true;
    for (const auto &prefix : exemptPaths_)
    {
        if (startsWith(path, prefix))
            return true;
    }
    return false;
}

HttpResponsePtr CongestionControl::makeRejection() const
{
    auto resp =
        HttpResponse::newHttpResponse(k429TooManyRequests, CT_NONE);
    resp->addHeader("Cache-Control", "no-store");
    resp->addHeader("X-Congestion-Control", "shed");
    if (retryAfterSeconds_ >= 0)
    {
        resp->addHeader("Retry-After",
                        std::to_string(retryAfterSeconds_));
    }
    return resp;
}

void CongestionControl::registerMetrics(
    const std::shared_ptr<monitoring::Registry> &registry)
{
    if (!registry || !limitCollector_)
        return;
    if (metricsRegistered_.exchange(true))
        return;
    const std::vector<std::shared_ptr<monitoring::CollectorBase>>
        collectors{limitCollector_,
                   inflightCollector_,
                   admittedCollector_,
                   rejectedCollector_};
    for (const auto &collector : collectors)
    {
        if (!collector)
            continue;
        try
        {
            registry->registerCollector(collector);
        }
        catch (const std::exception &e)
        {
            LOG_WARN << "CongestionControl: metric registration "
                        "failed: "
                     << e.what();
        }
    }
}

void CongestionControl::tryRegisterToPromExporter()
{
    if (metricsRegistered_.load() || promLookupDone_.load())
        return;
    promLookupDone_.store(true);
    auto *prom = app().getPlugin<PromExporter>();
    if (prom == nullptr)
        return;
    if (metricsRegistered_.exchange(true))
        return;
    const std::vector<std::shared_ptr<monitoring::CollectorBase>>
        collectors{limitCollector_,
                   inflightCollector_,
                   admittedCollector_,
                   rejectedCollector_};
    for (const auto &collector : collectors)
    {
        if (!collector)
            continue;
        try
        {
            prom->registerCollector(collector);
        }
        catch (const std::exception &e)
        {
            LOG_WARN << "CongestionControl: metric registration "
                        "failed: "
                     << e.what();
        }
    }
}

std::shared_ptr<CongestionControl::AdmissionToken>
CongestionControl::tokenFrom(const HttpRequestPtr &req) const
{
    if (!req)
        return nullptr;
    auto attrs = req->attributes();
    if (!attrs)
        return nullptr;
    const std::string key = tokenAttributeKey();
    if (!attrs->find(key))
        return nullptr;
    return attrs->get<std::shared_ptr<AdmissionToken>>(key);
}

void CongestionControl::releaseToken(
    const std::shared_ptr<AdmissionToken> &token, bool recordSample)
{
    if (!token || token->released.exchange(true))
        return;
    decrementClamped(inFlight_);
    setInflightGauge();
    if (!recordSample)
        return;
    const auto now = std::chrono::steady_clock::now();
    const double rttMs = std::chrono::duration<double, std::milli>(
                             now - token->admittedAt)
                             .count();
    if (!(rttMs > 0.0))
        return;
    if ((sampleCounter_.fetch_add(1, std::memory_order_relaxed) % 16) != 0)
        return;
    std::lock_guard<std::mutex> lock(mutex_);
    recordSampleLocked(rttMs, now);
}

void CongestionControl::tokenDestroyed()
{
    // RAII backstop (see ~AdmissionToken): the request died without
    // the pre-sending advice ever releasing the token. Return the
    // in-flight count; no RTT sample is meaningful for a request that
    // never completed, so sampling is skipped.
    decrementClamped(inFlight_);
    setInflightGauge();
}

void CongestionControl::recordSampleLocked(
    double rttMs, std::chrono::steady_clock::time_point now)
{
    if (!hasSample_)
    {
        shortRttMs_ = rttMs;
        longRttMs_ = rttMs;
        hasSample_ = true;
        lastSampleAt_ = now;
        return;
    }
    const double dtSeconds =
        std::chrono::duration<double>(now - lastSampleAt_).count();
    lastSampleAt_ = now;
    if (dtSeconds > 0.0 && longWindowSeconds_ > 0.0)
    {
        const double alpha =
            1.0 - std::exp(-dtSeconds / longWindowSeconds_);
        longRttMs_ += alpha * (rttMs - longRttMs_);
    }
    shortRttMs_ += smoothing_ * (rttMs - shortRttMs_);
    if (!(shortRttMs_ > 0.0) || !(longRttMs_ > 0.0))
        return;
    double gradient = longRttMs_ / shortRttMs_;
    if (gradient > 1.0)
        gradient = 1.0;
    if (gradient < kMinGradient)
        gradient = kMinGradient;
    double limit = limitDouble_.load();
    const double queue = queueSizeFactor_ * std::sqrt(limit);
    const double target = limit * gradient + queue;
    limit += smoothing_ * (target - limit);
    if (limit < minLimit_)
        limit = minLimit_;
    if (limit > maxLimit_)
        limit = maxLimit_;
    limitDouble_.store(limit);
    if (limitGauge_)
        limitGauge_->set(limit);
}

void CongestionControl::onComplete(const HttpRequestPtr &req)
{
    releaseToken(tokenFrom(req), true);
}

void CongestionControl::onPreRouting(const HttpRequestPtr &req,
                                     AdviceCallback &&callback,
                                     AdviceChainCallback &&chain)
{
    if (!enabled_.load() || isExemptPath(req->path()))
    {
        chain();
        return;
    }
    tryRegisterToPromExporter();
    ensureSweepScheduled();

    const auto limit = admissionLimit();
    const std::int64_t nowCount =
        inFlight_.fetch_add(1, std::memory_order_relaxed) + 1;
    if (static_cast<std::size_t>(nowCount > 0 ? nowCount : 0) > limit)
    {
        inFlight_.fetch_sub(1, std::memory_order_relaxed);
        rejectedCount_.fetch_add(1, std::memory_order_relaxed);
        if (rejectedCounter_)
            rejectedCounter_->increment();
        callback(makeRejection());
        return;
    }
    admittedCount_.fetch_add(1, std::memory_order_relaxed);
    if (admittedCounter_)
        admittedCounter_->increment();
    setInflightGauge();

    auto attrs = req->attributes();
    if (!attrs)
    {
        decrementClamped(inFlight_);
        setInflightGauge();
        chain();
        return;
    }
    auto token = std::make_shared<AdmissionToken>();
    token->admittedAt = std::chrono::steady_clock::now();
    // RAII backstop: if this request is destroyed before any response
    // is sent, ~AdmissionToken returns the in-flight count via owner.
    token->owner = weak_from_this();
    attrs->insert(tokenAttributeKey(), token);
    {
        std::lock_guard<std::mutex> lock(tokensMutex_);
        liveTokens_.emplace_back(token);
        if (liveTokens_.size() > 1024)
        {
            liveTokens_.erase(
                std::remove_if(liveTokens_.begin(),
                               liveTokens_.end(),
                               [](const std::weak_ptr<AdmissionToken>
                                      &weak) { return weak.expired(); }),
                liveTokens_.end());
        }
    }
    chain();
}

void CongestionControl::sweepExpired()
{
    if (inflightMaxAgeSeconds_ <= 0)
        return;
    std::vector<std::shared_ptr<AdmissionToken>> live;
    {
        std::lock_guard<std::mutex> lock(tokensMutex_);
        live.reserve(liveTokens_.size());
        for (const auto &weak : liveTokens_)
        {
            if (auto token = weak.lock())
                live.push_back(std::move(token));
        }
        liveTokens_.clear();
    }
    const auto now = std::chrono::steady_clock::now();
    const auto maxAge =
        std::chrono::seconds(inflightMaxAgeSeconds_);
    for (const auto &token : live)
    {
        if (now - token->admittedAt > maxAge)
        {
            releaseToken(token, false);
        }
        else
        {
            std::lock_guard<std::mutex> lock(tokensMutex_);
            liveTokens_.emplace_back(token);
        }
    }
}

void CongestionControl::ensureSweepScheduled()
{
    if (inflightMaxAgeSeconds_ <= 0)
        return;
    if (sweepScheduled_.exchange(true))
        return;
    auto *loop = app().getLoop();
    if (loop == nullptr)
    {
        sweepScheduled_.store(false);
        return;
    }
    scheduleSweep();
}

void CongestionControl::scheduleSweep()
{
    auto *loop = app().getLoop();
    if (loop == nullptr)
    {
        sweepScheduled_.store(false);
        return;
    }
    double intervalSeconds =
        static_cast<double>(inflightMaxAgeSeconds_) / 4.0;
    if (intervalSeconds < 1.0)
        intervalSeconds = 1.0;
    if (intervalSeconds > 60.0)
        intervalSeconds = 60.0;
    std::weak_ptr<CongestionControl> weakPtr = shared_from_this();
    loop->runAfter(intervalSeconds, [weakPtr]() {
        auto thisPtr = weakPtr.lock();
        if (!thisPtr)
            return;
        thisPtr->sweepExpired();
        thisPtr->scheduleSweep();
    });
}

void CongestionControl::initAndStart(const JsonValue &config)
{
    const JsonValue emptyObject(JsonValue::Type::Object);
    const JsonValue &cfg = config.isObject() ? config : emptyObject;
    if (!config.isNull() && !config.isObject())
    {
        LOG_ERROR << "CongestionControl: plugin config must be an "
                     "object, using defaults";
    }

    double initialLimit = readDouble(cfg, "initial_limit", 100.0);
    minLimit_ = readDouble(cfg, "min_limit", 10.0);
    maxLimit_ = readDouble(cfg, "max_limit", 10000.0);
    if (minLimit_ < 1.0)
        minLimit_ = 1.0;
    if (maxLimit_ < minLimit_)
        maxLimit_ = minLimit_;
    if (initialLimit < minLimit_)
        initialLimit = minLimit_;
    if (initialLimit > maxLimit_)
        initialLimit = maxLimit_;
    limitDouble_.store(initialLimit);

    smoothing_ = readDouble(cfg, "smoothing", 0.2);
    if (!(smoothing_ > 0.0) || smoothing_ > 1.0)
    {
        LOG_WARN << "CongestionControl: config 'smoothing' ("
                 << smoothing_ << ") outside (0, 1], using 0.2";
        smoothing_ = 0.2;
    }
    longWindowSeconds_ = readDouble(cfg, "long_window_seconds", 60.0);
    if (!(longWindowSeconds_ > 0.0))
    {
        LOG_WARN << "CongestionControl: config "
                    "'long_window_seconds' must be positive, "
                    "using 60";
        longWindowSeconds_ = 60.0;
    }
    queueSizeFactor_ = readDouble(cfg, "queue_size_factor", 1.0);
    if (queueSizeFactor_ < 0.0)
    {
        LOG_WARN << "CongestionControl: config "
                    "'queue_size_factor' is negative, using 1.0";
        queueSizeFactor_ = 1.0;
    }
    if (cfg.isMember("retry_after_seconds") &&
        cfg["retry_after_seconds"].isNumeric())
    {
        retryAfterSeconds_ =
            static_cast<int>(cfg["retry_after_seconds"].asInt64());
    }
    if (cfg.isMember("inflight_max_age_seconds") &&
        cfg["inflight_max_age_seconds"].isNumeric())
    {
        inflightMaxAgeSeconds_ = static_cast<int>(
            cfg["inflight_max_age_seconds"].asInt64());
        if (inflightMaxAgeSeconds_ < 0)
            inflightMaxAgeSeconds_ = 600;
    }
    if (cfg.isMember("exempt_paths"))
    {
        const auto &value = cfg["exempt_paths"];
        if (value.isArray())
        {
            for (const auto &element : value)
            {
                if (element.isString())
                {
                    auto prefix = element.asString();
                    if (!prefix.empty() && prefix.front() == '/')
                        exemptPaths_.push_back(std::move(prefix));
                    else
                        LOG_ERROR << "CongestionControl: "
                                     "exempt_paths entry must "
                                     "start with '/', skipping it";
                }
                else
                {
                    LOG_ERROR << "CongestionControl: exempt_paths "
                                 "entries must be strings, "
                                 "skipping entry";
                }
            }
        }
        else
        {
            LOG_ERROR << "CongestionControl: config "
                         "'exempt_paths' must be an array";
        }
    }

    limitCollector_ = std::make_shared<monitoring::Collector<
        monitoring::Gauge>>("drogon_congestion_limit",
                            "Current adaptive admission limit",
                            std::vector<std::string>{});
    inflightCollector_ = std::make_shared<monitoring::Collector<
        monitoring::Gauge>>("drogon_congestion_inflight",
                            "Currently admitted in-flight requests",
                            std::vector<std::string>{});
    admittedCollector_ = std::make_shared<monitoring::Collector<
        monitoring::Counter>>("drogon_congestion_admitted_total",
                              "Requests admitted by congestion "
                              "control",
                              std::vector<std::string>{});
    rejectedCollector_ = std::make_shared<monitoring::Collector<
        monitoring::Counter>>("drogon_congestion_rejected_total",
                              "Requests shed with 429 by congestion "
                              "control",
                              std::vector<std::string>{});
    limitGauge_ =
        limitCollector_->metric(std::vector<std::string>{});
    limitGauge_->set(initialLimit);
    inflightGauge_ =
        inflightCollector_->metric(std::vector<std::string>{});
    admittedCounter_ =
        admittedCollector_->metric(std::vector<std::string>{});
    rejectedCounter_ =
        rejectedCollector_->metric(std::vector<std::string>{});

    enabled_.store(readBool(cfg, "enabled", true));
    if (!enabled_.load())
    {
        LOG_WARN << "CongestionControl: disabled by config "
                    "'enabled': false; advices will pass requests "
                    "through";
    }

    liveTokens_.reserve(1024);
    std::weak_ptr<CongestionControl> weakPtr = shared_from_this();
    app().registerPreRoutingAdvice(
        [weakPtr](const HttpRequestPtr &req, AdviceCallback &&callback,
                  AdviceChainCallback &&chain) {
            auto thisPtr = weakPtr.lock();
            if (!thisPtr)
            {
                chain();
                return;
            }
            thisPtr->onPreRouting(req,
                                  std::move(callback),
                                  std::move(chain));
        });
    app().registerPreSendingAdvice(
        [weakPtr](const HttpRequestPtr &req,
                  const HttpResponsePtr &resp) {
            (void)resp;
            auto thisPtr = weakPtr.lock();
            if (!thisPtr)
                return;
            thisPtr->onComplete(req);
        });
    ensureSweepScheduled();
    LOG_TRACE << "CongestionControl: initial_limit=" << initialLimit
              << " min=" << minLimit_ << " max=" << maxLimit_
              << " smoothing=" << smoothing_
              << " long_window=" << longWindowSeconds_ << "s";
}

void CongestionControl::shutdown()
{
    setEnabled(false);
    LOG_TRACE << "CongestionControl plugin is shutdown!";
}

}
}
