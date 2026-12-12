#pragma once

#include <drogon/exports.h>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace drogon
{
namespace nosql
{
struct RabbitConnectionConfig
{
    std::string host{"localhost"};
    uint16_t port{5672};
    std::string vhost{"/"};
    std::string username{"guest"};
    std::string password{"guest"};
    bool useTls{false};
    std::string caCertFile;
    std::string clientCertFile;
    std::string clientKeyFile;
    bool verifyPeer{true};
    bool verifyHostname{true};
    int heartbeatSeconds{60};
};
struct RabbitHeaderValue
{
    enum class Kind
    {
        kString,
        kBytes,
        kInt32,
        kInt64,
        kDouble,
        kBool,
        kDecimal,
        kTimestamp,
        kUnsupported
    };

    Kind kind{Kind::kString};
    std::string stringValue;
    int64_t intValue{0};
    double doubleValue{0.0};
    bool boolValue{false};
    uint8_t decimalScale{0};

    static RabbitHeaderValue makeString(std::string value)
    {
        RabbitHeaderValue out;
        out.kind = Kind::kString;
        out.stringValue = std::move(value);
        return out;
    }
    static RabbitHeaderValue makeBytes(std::string value)
    {
        RabbitHeaderValue out;
        out.kind = Kind::kBytes;
        out.stringValue = std::move(value);
        return out;
    }
    static RabbitHeaderValue makeInt(int64_t value)
    {
        RabbitHeaderValue out;
        if (value >= INT32_MIN && value <= INT32_MAX)
        {
            out.kind = Kind::kInt32;
        }
        else
        {
            out.kind = Kind::kInt64;
        }
        out.intValue = value;
        return out;
    }
    static RabbitHeaderValue makeDouble(double value)
    {
        RabbitHeaderValue out;
        out.kind = Kind::kDouble;
        out.doubleValue = value;
        return out;
    }
    static RabbitHeaderValue makeBool(bool value)
    {
        RabbitHeaderValue out;
        out.kind = Kind::kBool;
        out.boolValue = value;
        return out;
    }
    static RabbitHeaderValue makeTimestamp(int64_t epochSeconds)
    {
        RabbitHeaderValue out;
        out.kind = Kind::kTimestamp;
        out.intValue = epochSeconds;
        return out;
    }
    static RabbitHeaderValue makeDecimal(int64_t scaled, uint8_t scale)
    {
        RabbitHeaderValue out;
        out.kind = Kind::kDecimal;
        out.intValue = scaled;
        out.decimalScale = scale;
        return out;
    }
    static RabbitHeaderValue makeUnsupported()
    {
        RabbitHeaderValue out;
        out.kind = Kind::kUnsupported;
        return out;
    }
    std::string asString() const
    {
        char buf[64];
        switch (kind)
        {
            case Kind::kString:
            case Kind::kBytes:
                return stringValue;
            case Kind::kDecimal:
                if (!stringValue.empty())
                {
                    return stringValue;
                }
                {
                    const bool neg = intValue < 0;
                    std::string digits =
                        std::to_string(neg
                                           ? static_cast<uint64_t>(
                                                 -(intValue + 1)) +
                                                 1
                                           : static_cast<uint64_t>(intValue));
                    if (decimalScale == 0)
                    {
                        return neg ? "-" + digits : digits;
                    }
                    if (digits.size() <= decimalScale)
                    {
                        digits.insert(0, decimalScale + 1 - digits.size(),
                                      '0');
                    }
                    const size_t point = digits.size() - decimalScale;
                    std::string out = digits.substr(0, point) + "." +
                                      digits.substr(point);
                    return neg ? "-" + out : out;
                }
            case Kind::kInt32:
            case Kind::kInt64:
            case Kind::kTimestamp:
                std::snprintf(buf, sizeof(buf), "%lld",
                              static_cast<long long>(intValue));
                return buf;
            case Kind::kDouble:
                std::snprintf(buf, sizeof(buf), "%.17g", doubleValue);
                return buf;
            case Kind::kBool:
                return boolValue ? "true" : "false";
            case Kind::kUnsupported:
            default:
                return std::string{};
        }
    }

    bool operator==(const RabbitHeaderValue &other) const
    {
        return kind == other.kind && stringValue == other.stringValue &&
               intValue == other.intValue &&
               doubleValue == other.doubleValue &&
               boolValue == other.boolValue &&
               decimalScale == other.decimalScale;
    }
    bool operator!=(const RabbitHeaderValue &other) const
    {
        return !(*this == other);
    }
};
struct RabbitPublishResult
{
    bool confirmed{false};
    bool returned{false};
    uint64_t sequenceNo{0};
    std::string exchange;
    std::string routingKey;
    std::string messageId;
    std::string correlationId;
};
struct RabbitMessage
{
    std::string exchange;
    std::string routingKey;
    std::string queue;
    std::string consumerTag;
    uint64_t deliveryTag{0};
    bool redelivered{false};
    std::string body;
    std::optional<std::string> contentType;
    std::optional<std::string> messageId;
    std::optional<std::string> correlationId;
    std::optional<std::string> replyTo;
    std::optional<std::string> expiration;
    std::optional<std::string> type;
    std::optional<std::string> userId;
    std::optional<std::string> appId;
    std::optional<uint64_t> timestampMs;
    int deliveryMode{0};
    int priority{-1};

    bool persistent() const
    {
        return deliveryMode == 2;
    }
    std::vector<std::pair<std::string, RabbitHeaderValue>> headers;
    std::optional<RabbitHeaderValue> headerValue(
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

    std::optional<std::string> headerString(const std::string &name) const
    {
        auto value = headerValue(name);
        if (!value)
        {
            return std::nullopt;
        }
        return value->asString();
    }
};
struct RabbitQueueDeclareResponse
{
    std::string name;
    uint32_t messageCount{0};
    uint32_t consumerCount{0};
};
enum class RabbitExchangeType
{
    kDirect,
    kFanout,
    kTopic,
    kHeaders
};

inline const char *rabbitExchangeTypeName(RabbitExchangeType type)
{
    switch (type)
    {
        case RabbitExchangeType::kDirect:
            return "direct";
        case RabbitExchangeType::kFanout:
            return "fanout";
        case RabbitExchangeType::kTopic:
            return "topic";
        case RabbitExchangeType::kHeaders:
            return "headers";
    }
    return "direct";
}

using RabbitPublishResultCallback =
    std::function<void(const RabbitPublishResult &)>;
using RabbitMessageCallback = std::function<void(const RabbitMessage &)>;
}
}
