#pragma once
#include <drogon/nosql/KafkaException.h>
#include <librdkafka/rdkafka.h>
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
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

// OffsetWatermark tracks, per topic-partition, the next offset that may be
// committed: the first offset after the longest contiguous run of
// successfully handled messages. Recording only the latest handled offset
// (the previous behavior) lets a later success skip over an earlier failed
// message when commit() runs. Successes ahead of a gap are remembered in a
// bounded set; if the set fills, further ahead-successes are forgotten and
// those messages are simply redelivered after the gap commits
// (at-least-once is preserved, memory stays bounded).
//
// Not internally synchronized: KafkaConsumerImpl guards every call with its
// mutex_, matching how the replaced stored-offset map was used.
class OffsetWatermark
{
  public:
    static constexpr size_t kMaxAheadPerPartition = 10000;

    void recordHandled(const std::string &topic,
                       int32_t partition,
                       int64_t offset) noexcept
    {
        try
        {
            auto &partitions = committed_[topic];
            auto it = partitions.find(partition);
            if (it == partitions.end())
            {
                partitions.emplace(partition, offset + 1);
                return;
            }
            int64_t next = it->second;
            if (offset < next)
            {
                return;
            }
            if (offset == next)
            {
                ++next;
                auto topicIt = ahead_.find(topic);
                if (topicIt != ahead_.end())
                {
                    auto partIt = topicIt->second.find(partition);
                    if (partIt != topicIt->second.end())
                    {
                        auto &ahead = partIt->second;
                        while (true)
                        {
                            auto found = ahead.find(next);
                            if (found == ahead.end())
                            {
                                break;
                            }
                            ahead.erase(found);
                            ++next;
                        }
                        if (ahead.empty())
                        {
                            topicIt->second.erase(partIt);
                        }
                    }
                    if (topicIt->second.empty())
                    {
                        ahead_.erase(topicIt);
                    }
                }
                it->second = next;
                return;
            }
            auto &ahead = ahead_[topic][partition];
            if (ahead.size() < kMaxAheadPerPartition)
            {
                ahead.insert(offset);
            }
        }
        catch (...)
        {
            // Allocation failure: forget the record. The offset stays
            // uncommitted and the message is redelivered later.
        }
    }

    std::optional<int64_t> committedNext(const std::string &topic,
                                         int32_t partition) const
    {
        const auto topicIt = committed_.find(topic);
        if (topicIt == committed_.end())
        {
            return std::nullopt;
        }
        const auto partIt = topicIt->second.find(partition);
        if (partIt == topicIt->second.end())
        {
            return std::nullopt;
        }
        return partIt->second;
    }

    void eraseTopicPartition(const std::string &topic, int32_t partition)
    {
        const auto topicIt = committed_.find(topic);
        if (topicIt != committed_.end())
        {
            topicIt->second.erase(partition);
            if (topicIt->second.empty())
            {
                committed_.erase(topicIt);
            }
        }
        const auto aheadTopicIt = ahead_.find(topic);
        if (aheadTopicIt != ahead_.end())
        {
            aheadTopicIt->second.erase(partition);
            if (aheadTopicIt->second.empty())
            {
                ahead_.erase(aheadTopicIt);
            }
        }
    }

    const std::map<std::string, std::map<int32_t, int64_t>> &committed() const
    {
        return committed_;
    }

  private:
    std::map<std::string, std::map<int32_t, int64_t>> committed_;
    std::map<std::string, std::map<int32_t, std::set<int64_t>>> ahead_;
};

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
