#include <drogon/plugins/PromExporter.h>
#include <drogon/HttpAppFramework.h>
#include <drogon/utils/Utilities.h>
#include <cstdlib>
#include <drogon/utils/monitoring/Counter.h>
#include <drogon/utils/monitoring/Gauge.h>
#include <drogon/utils/monitoring/Histogram.h>
#include <drogon/utils/monitoring/Collector.h>

using namespace drogon;
using namespace drogon::monitoring;
using namespace drogon::plugin;

void PromExporter::initAndStart(const JsonValue &config)
{
    path_ = config.get("path", path_).asString();
    LOG_TRACE << path_;
    if (config.isMember("bearer_token_env") &&
        config["bearer_token_env"].isString())
    {
        bearerConfigured_ = true;
        const std::string envName = config["bearer_token_env"].asString();
        const char *value = envName.empty() ? nullptr : std::getenv(envName.c_str());
        if (value != nullptr && value[0] != '\0')
        {
            bearerToken_ = value;
        }
        else
        {
            LOG_ERROR << "PromExporter: bearer_token_env '" << envName
                      << "' is not set or empty; " << path_
                      << " will reject all scrapes";
        }
    }
    else
    {
        LOG_WARN << "PromExporter: no bearer_token_env configured; "
                 << path_ << " is unauthenticated";
    }
    auto &app = drogon::app();
    std::weak_ptr<PromExporter> weakPtr = shared_from_this();
    app.registerHandler(
        path_,
        [weakPtr](const HttpRequestPtr &req,
                  std::function<void(const HttpResponsePtr &)> &&callback) {
            auto thisPtr = weakPtr.lock();
            if (!thisPtr)
            {
                auto resp = HttpResponse::newNotFoundResponse(req);
                callback(resp);
                return;
            }
            if (thisPtr->bearerConfigured_)
            {
                bool authorized = false;
                if (!thisPtr->bearerToken_.empty())
                {
                    const std::string expected =
                        "Bearer " + thisPtr->bearerToken_;
                    authorized = utils::constantTimeEqual(
                        req->getHeader("Authorization"), expected);
                }
                if (!authorized)
                {
                    auto resp = HttpResponse::newHttpResponse(
                        k401Unauthorized, CT_TEXT_PLAIN);
                    resp->setBody("Unauthorized");
                    callback(resp);
                    return;
                }
            }
            auto resp = HttpResponse::newHttpResponse();
            resp->setBody(thisPtr->exportMetrics());
            resp->setContentTypeCode(CT_TEXT_PLAIN);
            resp->setExpiredTime(5);
            callback(resp);
        },
        {Get, Options},
        "PromExporter");
    if (config.isMember("collectors"))
    {
        std::lock_guard<std::mutex> guard(mutex_);
        auto &collectors = config["collectors"];
        if (collectors.isArray())
        {
            for (auto const &collector : collectors)
            {
                if (collector.isObject())
                {
                    // Validate types before asString(): a non-string
                    // value would otherwise throw out of initAndStart
                    // and abort plugin startup. A missing member reads
                    // as null, which asString() maps to "".
                    const JsonValue &nameValue = collector["name"];
                    const JsonValue &typeValue = collector["type"];
                    const JsonValue &helpValue = collector["help"];
                    if (!nameValue.isString() ||
                        nameValue.asString().empty())
                    {
                        LOG_ERROR
                            << "collector name must be a non-empty "
                               "string!";
                        continue;
                    }
                    if (!typeValue.isString())
                    {
                        LOG_ERROR << "collector type must be a string!";
                        continue;
                    }
                    if (!helpValue.isNull() && !helpValue.isString())
                    {
                        LOG_ERROR << "collector help must be a string!";
                        continue;
                    }
                    auto name = nameValue.asString();
                    auto type = typeValue.asString();
                    auto help = helpValue.asString();
                    auto labels = collector["labels"];
                    if (labels.isArray())
                    {
                        std::vector<std::string> labelNames;
                        for (auto const &label : labels)
                        {
                            if (label.isString())
                            {
                                labelNames.push_back(label.asString());
                            }
                            else
                            {
                                LOG_ERROR << "label name must be a string!";
                            }
                        }
                        if (type == "counter")
                        {
                            auto counterCollector =
                                std::make_shared<Collector<Counter>>(
                                    name, help, labelNames);
                            collectors_.insert(
                                std::make_pair(name, counterCollector));
                        }
                        else if (type == "gauge")
                        {
                            auto gaugeCollector =
                                std::make_shared<Collector<Gauge>>(name,
                                                                   help,
                                                                   labelNames);
                            collectors_.insert(
                                std::make_pair(name, gaugeCollector));
                        }
                        else if (type == "histogram")
                        {
                            auto histogramCollector =
                                std::make_shared<Collector<Histogram>>(
                                    name, help, labelNames);
                            collectors_.insert(
                                std::make_pair(name, histogramCollector));
                        }
                        else
                        {
                            LOG_ERROR << "Unknown collector type: " << type;
                        }
                    }
                    else
                    {
                        LOG_ERROR << "labels must be an array!";
                    }
                }
                else
                {
                    LOG_ERROR << "collector must be an object!";
                }
            }
        }
        else
        {
            LOG_ERROR << "collectors must be an array!";
        }
    }
}

static void appendEscapedPromValue(std::string &out, std::string_view value)
{
    for (const char ch : value)
    {
        if (ch == '\\')
            out.append("\\\\");
        else if (ch == '"')
            out.append("\\\"");
        else if (ch == '\n')
            out.append("\\n");
        else
            out.push_back(ch);
    }
}

static std::string exportCollector(
    const std::shared_ptr<CollectorBase> &collector)
{
    auto sampleGroups = collector->collect();
    std::string res;
    res.append("# HELP ").append(collector->name()).append(" ");
    appendEscapedPromValue(res, collector->help());
    res.append("\n");
    res.append("# TYPE ")
        .append(collector->name())
        .append(" ")
        .append(collector->type())
        .append("\n");
    for (auto const &sampleGroup : sampleGroups)
    {
        auto const &metricPtr = sampleGroup.metric;
        auto const &samples = sampleGroup.samples;
        for (auto &sample : samples)
        {
            res.append(sample.name);
            if (!sample.exLabels.empty() || !metricPtr->labels().empty())
            {
                res.append("{");
                for (auto const &label : metricPtr->labels())
                {
                    res.append(label.first).append("=\"");
                    appendEscapedPromValue(res, label.second);
                    res.append("\",");
                }
                for (auto const &label : sample.exLabels)
                {
                    res.append(label.first).append("=\"");
                    appendEscapedPromValue(res, label.second);
                    res.append("\",");
                }
                res.pop_back();
                res.append("}");
            }
            res.append(" ").append(std::to_string(sample.value));
            if (sample.timestamp.microSecondsSinceEpoch() > 0)
            {
                res.append(" ")
                    .append(std::to_string(
                        sample.timestamp.microSecondsSinceEpoch() / 1000))
                    .append("\n");
            }
            else
            {
                res.append("\n");
            }
        }
    }
    return res;
}

std::string PromExporter::exportMetrics()
{
    std::vector<std::shared_ptr<CollectorBase>> snapshot;
    {
        std::lock_guard<std::mutex> guard(mutex_);
        snapshot.reserve(collectors_.size());
        for (auto const &collector : collectors_)
        {
            snapshot.push_back(collector.second);
        }
    }
    std::string result;
    for (auto const &collector : snapshot)
    {
        result.append(exportCollector(collector));
    }
    return result;
}

void PromExporter::registerCollector(
    const std::shared_ptr<drogon::monitoring::CollectorBase> &collector)
{
    std::lock_guard<std::mutex> guard(mutex_);
    if (collectors_.find(collector->name()) != collectors_.end())
    {
        throw std::runtime_error("The collector named " + collector->name() +
                                 " has been registered!");
    }
    collectors_.insert(std::make_pair(collector->name(), collector));
}

std::shared_ptr<drogon::monitoring::CollectorBase> PromExporter::getCollector(
    const std::string &name) const noexcept(false)
{
    std::lock_guard<std::mutex> guard(mutex_);
    auto iter = collectors_.find(name);
    if (iter != collectors_.end())
    {
        return iter->second;
    }
    else
    {
        throw std::runtime_error("Can't find the collector named " + name);
    }
}

std::vector<std::shared_ptr<drogon::monitoring::CollectorBase>>
PromExporter::collectors() const
{
    std::lock_guard<std::mutex> guard(mutex_);
    std::vector<std::shared_ptr<drogon::monitoring::CollectorBase>> result;
    result.reserve(collectors_.size());
    for (auto const &kv : collectors_)
        result.push_back(kv.second);
    return result;
}
