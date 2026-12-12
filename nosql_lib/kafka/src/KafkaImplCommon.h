#pragma once
#include <drogon/nosql/KafkaException.h>
#include <librdkafka/rdkafka.h>
#include <algorithm>
#include <cctype>
#include <memory>
#include <string>
#include <utility>

namespace drogon
{
namespace nosql
{
namespace kafka_internal
{
struct RdKafkaDestroy
{
    void operator()(rd_kafka_t *p) const noexcept
    {
        if (p)
        {
            rd_kafka_destroy(p);
        }
    }
};
struct TopicDestroy
{
    void operator()(rd_kafka_topic_t *p) const noexcept
    {
        if (p)
        {
            rd_kafka_topic_destroy(p);
        }
    }
};
struct ConfDestroy
{
    void operator()(rd_kafka_conf_t *p) const noexcept
    {
        if (p)
        {
            rd_kafka_conf_destroy(p);
        }
    }
};
struct EventDestroy
{
    void operator()(rd_kafka_event_t *p) const noexcept
    {
        if (p)
        {
            rd_kafka_event_destroy(p);
        }
    }
};
struct TopicPartitionListDestroy
{
    void operator()(rd_kafka_topic_partition_list_t *p) const noexcept
    {
        if (p)
        {
            rd_kafka_topic_partition_list_destroy(p);
        }
    }
};
struct HeadersDestroy
{
    void operator()(rd_kafka_headers_t *p) const noexcept
    {
        if (p)
        {
            rd_kafka_headers_destroy(p);
        }
    }
};

using RdKafkaPtr = std::unique_ptr<rd_kafka_t, RdKafkaDestroy>;
using TopicPtr = std::unique_ptr<rd_kafka_topic_t, TopicDestroy>;
using ConfPtr = std::unique_ptr<rd_kafka_conf_t, ConfDestroy>;
using EventPtr = std::unique_ptr<rd_kafka_event_t, EventDestroy>;
using TopicPartitionListPtr =
    std::unique_ptr<rd_kafka_topic_partition_list_t,
                    TopicPartitionListDestroy>;
using HeadersPtr = std::unique_ptr<rd_kafka_headers_t, HeadersDestroy>;
inline KafkaException makeKafkaException(
    rd_kafka_resp_err_t err,
    const char *context,
    KafkaErrorCode fallbackCode = KafkaErrorCode::kDeliveryError)
{
    KafkaErrorCode code = fallbackCode;
    bool retryable = false;
    switch (err)
    {
        case RD_KAFKA_RESP_ERR__QUEUE_FULL:
            code = KafkaErrorCode::kQueueFull;
            retryable = true;
            break;
        case RD_KAFKA_RESP_ERR_MSG_SIZE_TOO_LARGE:
            code = KafkaErrorCode::kMessageTooLarge;
            break;
        case RD_KAFKA_RESP_ERR__UNKNOWN_TOPIC:
        case RD_KAFKA_RESP_ERR_UNKNOWN_TOPIC_OR_PART:
            code = KafkaErrorCode::kUnknownTopic;
            break;
        case RD_KAFKA_RESP_ERR__MSG_TIMED_OUT:
        case RD_KAFKA_RESP_ERR__TIMED_OUT:
        case RD_KAFKA_RESP_ERR_REQUEST_TIMED_OUT:
            code = KafkaErrorCode::kTimeout;
            retryable = true;
            break;
        case RD_KAFKA_RESP_ERR__ALL_BROKERS_DOWN:
        case RD_KAFKA_RESP_ERR__TRANSPORT:
        case RD_KAFKA_RESP_ERR__RESOLVE:
        case RD_KAFKA_RESP_ERR__AUTHENTICATION:
            code = KafkaErrorCode::kConnection;
            retryable = true;
            break;
        case RD_KAFKA_RESP_ERR__RETRY:
            code = fallbackCode;
            retryable = true;
            break;
        default:
            break;
    }
    std::string message(context);
    message += ": ";
    const char *name = rd_kafka_err2str(err);
    message += name ? name : "unknown error";
    message += " (err=" + std::to_string(static_cast<int>(err)) + ")";
    return KafkaException(code, std::move(message), retryable);
}
inline KafkaException makeKafkaException(
    rd_kafka_error_t *error,
    const char *context,
    KafkaErrorCode fallbackCode = KafkaErrorCode::kDeliveryError)
{
    if (!error)
    {
        return KafkaException(fallbackCode,
                              std::string(context) +
                                  ": unknown error (null error object)");
    }
    auto code = rd_kafka_error_code(error);
    rd_kafka_error_destroy(error);
    return makeKafkaException(code, context, fallbackCode);
}
inline void validateKafkaTopicName(const std::string &topic)
{
    bool ok = !topic.empty() && topic.size() <= 249 && topic != "." &&
              topic != "..";
    if (ok)
    {
        for (char c : topic)
        {
            auto u = static_cast<unsigned char>(c);
            if (!std::isalnum(u) && c != '.' && c != '_' && c != '-')
            {
                ok = false;
                break;
            }
        }
    }
    if (!ok)
    {
        throw KafkaException(KafkaErrorCode::kInvalidArgument,
                             "invalid kafka topic name");
    }
}

inline bool isCredentialOption(const char *option)
{
    std::string name(option);
    std::transform(name.begin(), name.end(), name.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    return name.find("password") != std::string::npos;
}
inline void setConfOption(rd_kafka_conf_t *conf,
                          const char *option,
                          const std::string &value)
{
    char errbuf[512];
    auto res = rd_kafka_conf_set(conf, option, value.c_str(), errbuf,
                                 sizeof(errbuf));
    if (res != RD_KAFKA_CONF_OK)
    {
        throw KafkaException(
            KafkaErrorCode::kConfigError,
            std::string("failed to set kafka config '") + option +
                (isCredentialOption(option)
                     ? "' (value redacted)"
                     : "': " + std::string(errbuf)));
    }
}
}
}
}
