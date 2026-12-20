#pragma once

#include <drogon/exports.h>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace drogon
{
namespace nosql
{
struct KafkaProduceResult
{
    std::string topic;
    int32_t partition{-1};
    int64_t offset{-1};
};
enum class KafkaTimestampType : int
{
    kNotAvailable = -1,
    kCreateTime = 0,
    kLogAppendTime = 1
};
struct KafkaMessage
{
    std::string topic;
    int32_t partition{-1};
    int64_t offset{-1};
    std::string key;
    std::string value;
    std::vector<std::pair<std::string, std::string>> headers;
    int64_t timestampMs{-1};
    KafkaTimestampType timestampType{KafkaTimestampType::kNotAvailable};
    std::optional<std::string> headerValue(
        const std::string &name) const
    {
        for (auto it = headers.rbegin(); it != headers.rend(); ++it)
        {
            if (it->first == name)
            {
                return it->second;
            }
        }
        return std::nullopt;
    }
};

struct KafkaTopicPartition
{
    std::string topic;
    int32_t partition{-1};
};

enum class KafkaRebalanceEvent
{
    kAssigned,
    kRevoked,
    kLost
};

using KafkaResultCallback =
    std::function<void(const KafkaProduceResult &)>;
using KafkaMessageCallback = std::function<void(const KafkaMessage &)>;
using KafkaRebalanceCallback =
    std::function<void(KafkaRebalanceEvent,
                       const std::vector<KafkaTopicPartition> &)>;
}
}
