#pragma once

#include <drogon/exports.h>
#include <drogon/nosql/KafkaException.h>
#include <drogon/nosql/KafkaResult.h>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>

namespace drogon
{
namespace nosql
{
struct KafkaProducerConfig
{
    std::string brokers;
    std::string clientId{"drogon-kafka-producer"};
    int acks{-1};
    std::string compression{"none"};
    int lingerMs{0};
    int flushTimeoutMs{5000};
    int statisticsIntervalMs{0};
    std::map<std::string, std::string> extra;
};

using KafkaStatsCallback = std::function<void(const std::string &json)>;
class DROGON_EXPORT KafkaProducer
{
  public:
    static std::shared_ptr<KafkaProducer> newKafkaProducer(
        const KafkaProducerConfig &config);

    virtual void produce(
        const std::string &topic,
        std::string_view key,
        std::string_view value,
        const std::map<std::string, std::string> &headers,
        KafkaResultCallback &&resultCallback,
        KafkaExceptionCallback &&exceptionCallback) = 0;

    void produce(const std::string &topic,
                 std::string_view key,
                 std::string_view value,
                 KafkaResultCallback &&resultCallback,
                 KafkaExceptionCallback &&exceptionCallback)
    {
        produce(topic, key, value, {}, std::move(resultCallback),
                std::move(exceptionCallback));
    }
    virtual int flush(int timeoutMs) = 0;
    virtual void setStatsCallback(KafkaStatsCallback callback) = 0;

    virtual ~KafkaProducer() = default;
};

using KafkaProducerPtr = std::shared_ptr<KafkaProducer>;
}
}
