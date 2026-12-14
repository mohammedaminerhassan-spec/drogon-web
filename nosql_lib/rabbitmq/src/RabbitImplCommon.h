#pragma once
#include <drogon/nosql/RabbitException.h>
#include <drogon/nosql/RabbitResult.h>
// rabbitmq-c >= 2.x deprecates the flat <amqp.h> spellings with #warning
// and canonicalizes to <rabbitmq-c/...>; older installs only ship the
// flat headers. Prefer the canonical path when present.
#if defined(__has_include)
#if __has_include(<rabbitmq-c/amqp.h>)
#include <rabbitmq-c/amqp.h>
#include <rabbitmq-c/ssl_socket.h>
#include <rabbitmq-c/tcp_socket.h>
#else
#include <amqp.h>
#include <amqp_ssl_socket.h>
#include <amqp_tcp_socket.h>
#endif
#else
#include <amqp.h>
#include <amqp_ssl_socket.h>
#include <amqp_tcp_socket.h>
#endif
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace drogon
{
namespace nosql
{
namespace rabbit_internal
{
struct RabbitConnection
{
    amqp_connection_state_t state{nullptr};
    ~RabbitConnection()
    {
        if (state)
        {
            amqp_destroy_connection(state);
        }
    }
    RabbitConnection() = default;
    RabbitConnection(const RabbitConnection &) = delete;
    RabbitConnection &operator=(const RabbitConnection &) = delete;
    RabbitConnection(RabbitConnection &&other) noexcept
        : state(other.state)
    {
        other.state = nullptr;
    }
    RabbitConnection &operator=(RabbitConnection &&other) noexcept
    {
        if (this != &other)
        {
            reset(other.state);
            other.state = nullptr;
        }
        return *this;
    }
    amqp_connection_state_t get() const
    {
        return state;
    }
    explicit operator bool() const
    {
        return state != nullptr;
    }
    void reset(amqp_connection_state_t p = nullptr)
    {
        if (state && state != p)
        {
            amqp_destroy_connection(state);
        }
        state = p;
    }
};
inline std::string bytesToString(const amqp_bytes_t &bytes)
{
    if (!bytes.bytes || bytes.len == 0)
    {
        return std::string{};
    }
    return std::string(static_cast<const char *>(bytes.bytes), bytes.len);
}
inline amqp_bytes_t bytesFromView(std::string_view view)
{
    amqp_bytes_t out;
    out.len = view.size();
    out.bytes = const_cast<char *>(view.data());
    return out;
}

inline amqp_bytes_t emptyBytes()
{
    amqp_bytes_t out;
    out.len = 0;
    out.bytes = nullptr;
    return out;
}

inline amqp_table_t emptyTable()
{
    amqp_table_t out;
    out.num_entries = 0;
    out.entries = nullptr;
    return out;
}
inline RabbitException makeRabbitExceptionFromReplyCode(
    int replyCode,
    const std::string &replyText,
    const char *context)
{
    RabbitErrorCode code = RabbitErrorCode::kChannelError;
    bool retryable = false;
    switch (replyCode)
    {
        case 403:
            code = RabbitErrorCode::kAccessRefused;
            break;
        case 404:
            code = RabbitErrorCode::kNotFound;
            break;
        case 406:
            code = RabbitErrorCode::kPreconditionFailed;
            break;
        case 311:
            code = RabbitErrorCode::kQueueFull;
            retryable = true;
            break;
        case 320:
            code = RabbitErrorCode::kConnectionClosed;
            retryable = true;
            break;
        case 541:
            code = RabbitErrorCode::kInternalError;
            retryable = true;
            break;
        default:
            if (replyCode >= 500)
            {
                code = RabbitErrorCode::kConnectionClosed;
                retryable = true;
            }
            break;
    }
    std::string message(context);
    message += ": broker reply ";
    message += std::to_string(replyCode);
    if (!replyText.empty())
    {
        message += " ";
        message += replyText;
    }
    return RabbitException(code, std::move(message), retryable);
}
inline RabbitException makeRabbitExceptionFromStatus(int status,
                                                     const char *context)
{
    RabbitErrorCode code = RabbitErrorCode::kConnection;
    bool retryable = true;
    switch (status)
    {
        case AMQP_STATUS_CONNECTION_CLOSED:
            code = RabbitErrorCode::kConnectionClosed;
            break;
        case AMQP_STATUS_SOCKET_ERROR:
            code = RabbitErrorCode::kConnection;
            break;
        case AMQP_STATUS_UNEXPECTED_STATE:
        case AMQP_STATUS_BAD_AMQP_DATA:
            code = RabbitErrorCode::kInternalError;
            break;
        case AMQP_STATUS_SSL_ERROR:
        case AMQP_STATUS_SSL_PEER_VERIFY_FAILED:
        case AMQP_STATUS_SSL_HOSTNAME_VERIFY_FAILED:
        case AMQP_STATUS_SSL_CONNECTION_FAILED:
            code = RabbitErrorCode::kTlsError;
            retryable = false;
            break;
        case AMQP_STATUS_TIMEOUT:
        case AMQP_STATUS_HEARTBEAT_TIMEOUT:
            code = RabbitErrorCode::kTimeout;
            break;
        default:
            code = RabbitErrorCode::kConnection;
            break;
    }
    std::string message(context);
    message += ": ";
    const char *name = amqp_error_string2(status);
    message += name ? name : "unknown library error";
    message += " (status=" + std::to_string(status) + ")";
    return RabbitException(code, std::move(message), retryable);
}
inline RabbitException makeRabbitExceptionFromReply(
    const amqp_rpc_reply_t &reply,
    const char *context)
{
    if (reply.reply_type == AMQP_RESPONSE_LIBRARY_EXCEPTION)
    {
        return makeRabbitExceptionFromStatus(reply.library_error, context);
    }
    if (reply.reply_type == AMQP_RESPONSE_SERVER_EXCEPTION)
    {
        if (reply.reply.id == AMQP_CHANNEL_CLOSE_METHOD &&
            reply.reply.decoded)
        {
            const auto *decoded = static_cast<const amqp_channel_close_t *>(
                reply.reply.decoded);
            return makeRabbitExceptionFromReplyCode(
                decoded->reply_code, bytesToString(decoded->reply_text),
                context);
        }
        if (reply.reply.id == AMQP_CONNECTION_CLOSE_METHOD &&
            reply.reply.decoded)
        {
            const auto *decoded =
                static_cast<const amqp_connection_close_t *>(
                    reply.reply.decoded);
            return makeRabbitExceptionFromReplyCode(
                decoded->reply_code, bytesToString(decoded->reply_text),
                context);
        }
        return RabbitException(
            RabbitErrorCode::kChannelError,
            std::string(context) + ": server exception method id=" +
                std::to_string(reply.reply.id));
    }
    return RabbitException(RabbitErrorCode::kInternalError,
                           std::string(context) +
                               ": unexpected AMQP_RESPONSE_NORMAL");
}
inline void checkRpcReply(const amqp_rpc_reply_t &reply, const char *context)
{
    if (reply.reply_type != AMQP_RESPONSE_NORMAL)
    {
        throw makeRabbitExceptionFromReply(reply, context);
    }
}
inline void checkOkResult(const void *result,
                          amqp_connection_state_t conn,
                          const char *context)
{
    if (!result)
    {
        throw makeRabbitExceptionFromReply(amqp_get_rpc_reply(conn),
                                           context);
    }
}
inline void validateConnectionConfig(const RabbitConnectionConfig &config)
{
    if (config.host.empty())
    {
        throw RabbitException(RabbitErrorCode::kInvalidArgument,
                              "rabbitmq host must be non-empty");
    }
    if (config.heartbeatSeconds < 0)
    {
        throw RabbitException(
            RabbitErrorCode::kInvalidArgument,
            "rabbitmq heartbeatSeconds must be >= 0");
    }
    const bool hasCert = !config.clientCertFile.empty();
    const bool hasKey = !config.clientKeyFile.empty();
    if (hasCert != hasKey)
    {
        throw RabbitException(
            RabbitErrorCode::kTlsError,
            "rabbitmq TLS clientCertFile and clientKeyFile must be "
            "given together");
    }
}
inline RabbitConnection openConnection(const RabbitConnectionConfig &config)
{
    validateConnectionConfig(config);
    RabbitConnection conn;
    conn.reset(amqp_new_connection());
    if (!conn)
    {
        throw RabbitException(RabbitErrorCode::kInternalError,
                              "amqp_new_connection failed");
    }
    amqp_socket_t *socket = nullptr;
    if (config.useTls)
    {
        socket = amqp_ssl_socket_new(conn.get());
        if (!socket)
        {
            throw RabbitException(RabbitErrorCode::kTlsError,
                                  "amqp_ssl_socket_new failed");
        }
        if (!config.caCertFile.empty())
        {
            int status = amqp_ssl_socket_set_cacert(
                socket, config.caCertFile.c_str());
            if (status != AMQP_STATUS_OK)
            {
                throw makeRabbitExceptionFromStatus(
                    status, "amqp_ssl_socket_set_cacert");
            }
        }
        if (!config.clientCertFile.empty())
        {
            int status = amqp_ssl_socket_set_key(
                socket, config.clientCertFile.c_str(),
                config.clientKeyFile.c_str());
            if (status != AMQP_STATUS_OK)
            {
                throw makeRabbitExceptionFromStatus(
                    status, "amqp_ssl_socket_set_key");
            }
        }
        (void)amqp_ssl_socket_set_verify_peer(
            socket, config.verifyPeer ? 1 : 0);
        (void)amqp_ssl_socket_set_verify_hostname(
            socket, config.verifyHostname ? 1 : 0);
    }
    else
    {
        socket = amqp_tcp_socket_new(conn.get());
        if (!socket)
        {
            throw RabbitException(RabbitErrorCode::kConnection,
                                  "amqp_tcp_socket_new failed");
        }
    }
    {
        int status = amqp_socket_open(socket, config.host.c_str(),
                                      config.port);
        if (status != AMQP_STATUS_OK)
        {
            throw makeRabbitExceptionFromStatus(status,
                                                "amqp_socket_open");
        }
    }
    amqp_rpc_reply_t reply = amqp_login(
        conn.get(), config.vhost.c_str(), 0, 131072,
        config.heartbeatSeconds, AMQP_SASL_METHOD_PLAIN,
        config.username.c_str(), config.password.c_str());
    checkRpcReply(reply, "amqp_login");
    return conn;
}
inline void openChannel(amqp_connection_state_t conn, amqp_channel_t channel)
{
    checkOkResult(amqp_channel_open(conn, channel), conn,
                  "amqp_channel_open");
}
inline void closeChannelAndConnection(amqp_connection_state_t conn,
                                      amqp_channel_t channel)
{
    if (!conn)
    {
        return;
    }
    (void)amqp_channel_close(conn, channel, AMQP_REPLY_SUCCESS);
    (void)amqp_connection_close(conn, AMQP_REPLY_SUCCESS);
}
inline std::string formatDecimal(int64_t scaled, uint8_t scale)
{
    const bool negative = scaled < 0;
    const uint64_t magnitude =
        negative ? static_cast<uint64_t>(-(scaled + 1)) + 1
                 : static_cast<uint64_t>(scaled);
    std::string digits = std::to_string(magnitude);
    if (scale == 0)
    {
        return negative ? "-" + digits : digits;
    }
    if (digits.size() <= static_cast<size_t>(scale))
    {
        digits.insert(0, static_cast<size_t>(scale) + 1 - digits.size(),
                      '0');
    }
    const size_t point = digits.size() - scale;
    std::string out = digits.substr(0, point) + "." + digits.substr(point);
    return negative ? "-" + out : out;
}
inline RabbitHeaderValue headerValueFromField(
    const amqp_field_value_t &field)
{
    RabbitHeaderValue out;
    switch (field.kind)
    {
        case 'S':
            out.kind = RabbitHeaderValue::Kind::kString;
            out.stringValue = bytesToString(field.value.bytes);
            break;
        case 'x':
            out.kind = RabbitHeaderValue::Kind::kBytes;
            out.stringValue = bytesToString(field.value.bytes);
            break;
        case 'I':
            out.kind = RabbitHeaderValue::Kind::kInt32;
            out.intValue = field.value.i32;
            break;
        case 'i':
            out.kind = RabbitHeaderValue::Kind::kInt64;
            out.intValue = static_cast<int64_t>(field.value.u32);
            break;
        case 'L':
            out.kind = RabbitHeaderValue::Kind::kInt64;
            out.intValue = static_cast<int64_t>(field.value.u64);
            break;
        case 'l':
            out.kind = RabbitHeaderValue::Kind::kInt64;
            out.intValue = field.value.i64;
            break;
        case 'f':
            out.kind = RabbitHeaderValue::Kind::kDouble;
            out.doubleValue = field.value.f32;
            break;
        case 'd':
            out.kind = RabbitHeaderValue::Kind::kDouble;
            out.doubleValue = field.value.f64;
            break;
        case 't':
            out.kind = RabbitHeaderValue::Kind::kBool;
            out.boolValue = field.value.boolean != 0;
            break;
        case 'b':
            out.kind = RabbitHeaderValue::Kind::kInt32;
            out.intValue = field.value.i8;
            break;
        case 'B':
            out.kind = RabbitHeaderValue::Kind::kInt32;
            out.intValue = field.value.u8;
            break;
        case 's':
            out.kind = RabbitHeaderValue::Kind::kInt32;
            out.intValue = field.value.i16;
            break;
        case 'u':
            out.kind = RabbitHeaderValue::Kind::kInt32;
            out.intValue = field.value.u16;
            break;
        case 'T':
            out.kind = RabbitHeaderValue::Kind::kTimestamp;
            out.intValue = static_cast<int64_t>(field.value.u64);
            break;
        case 'D':
            out.kind = RabbitHeaderValue::Kind::kDecimal;
            out.decimalScale = field.value.decimal.decimals;
            out.intValue = field.value.decimal.value;
            out.stringValue =
                formatDecimal(out.intValue, out.decimalScale);
            break;
        case 'V':
            out.kind = RabbitHeaderValue::Kind::kUnsupported;
            break;
        case 'F':
        case 'A':
        default:
            out.kind = RabbitHeaderValue::Kind::kUnsupported;
            break;
    }
    return out;
}
inline void fieldFromHeaderValue(amqp_field_value_t &entry,
                                 const RabbitHeaderValue &value)
{
    switch (value.kind)
    {
        case RabbitHeaderValue::Kind::kBytes:
            entry.kind = 'x';
            entry.value.bytes = bytesFromView(value.stringValue);
            break;
        case RabbitHeaderValue::Kind::kInt32:
            entry.kind = 'I';
            entry.value.i32 = static_cast<int32_t>(value.intValue);
            break;
        case RabbitHeaderValue::Kind::kInt64:
            entry.kind = 'l';
            entry.value.i64 = value.intValue;
            break;
        case RabbitHeaderValue::Kind::kDouble:
            entry.kind = 'd';
            entry.value.f64 = value.doubleValue;
            break;
        case RabbitHeaderValue::Kind::kBool:
            entry.kind = 't';
            entry.value.boolean = value.boolValue ? 1 : 0;
            break;
        case RabbitHeaderValue::Kind::kTimestamp:
            entry.kind = 'T';
            entry.value.u64 = static_cast<uint64_t>(value.intValue);
            break;
        case RabbitHeaderValue::Kind::kDecimal:
            entry.kind = 'D';
            entry.value.decimal.decimals = value.decimalScale;
            entry.value.decimal.value =
                static_cast<uint32_t>(value.intValue);
            break;
        case RabbitHeaderValue::Kind::kString:
        case RabbitHeaderValue::Kind::kUnsupported:
        default:
            entry.kind = 'S';
            entry.value.bytes = bytesFromView(value.stringValue);
            break;
    }
}
inline amqp_table_t buildTable(
    const std::map<std::string, RabbitHeaderValue> &headers,
    std::vector<amqp_table_entry_t> &entriesOut)
{
    if (headers.empty())
    {
        return emptyTable();
    }
    entriesOut.clear();
    entriesOut.reserve(headers.size());
    for (const auto &[name, value] : headers)
    {
        entriesOut.push_back(amqp_table_entry_t{});
        amqp_table_entry_t &entry = entriesOut.back();
        entry.key = bytesFromView(name);
        fieldFromHeaderValue(entry.value, value);
    }
    amqp_table_t table;
    table.num_entries = static_cast<int>(entriesOut.size());
    table.entries = entriesOut.data();
    return table;
}
inline amqp_table_t buildTableInto(
    const std::map<std::string, RabbitHeaderValue> &headers,
    amqp_table_entry_t *entries,
    size_t capacity)
{
    if (headers.empty())
    {
        return emptyTable();
    }
    size_t count = 0;
    for (const auto &[name, value] : headers)
    {
        if (count >= capacity)
        {
            break;
        }
        amqp_table_entry_t &entry = entries[count];
        entry = amqp_table_entry_t{};
        entry.key = bytesFromView(name);
        fieldFromHeaderValue(entry.value, value);
        ++count;
    }
    amqp_table_t table;
    table.num_entries = static_cast<int>(count);
    table.entries = entries;
    return table;
}
inline std::vector<std::pair<std::string, RabbitHeaderValue>>
headersFromTable(const amqp_table_t &table)
{
    std::vector<std::pair<std::string, RabbitHeaderValue>> out;
    if (!table.entries || table.num_entries == 0)
    {
        return out;
    }
    out.reserve(table.num_entries);
    for (size_t i = 0; i < table.num_entries; ++i)
    {
        const amqp_table_entry_t &tableEntry = table.entries[i];
        out.emplace_back(bytesToString(tableEntry.key),
                         headerValueFromField(tableEntry.value));
    }
    return out;
}
inline std::string makeAutoId(const char *prefix)
{
    static std::atomic<uint64_t> counter{0};
    thread_local std::mt19937_64 rng(
        std::random_device{}() ^
        static_cast<uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    const uint64_t n = counter.fetch_add(1, std::memory_order_relaxed);
    const uint64_t r = rng();
    const uint64_t ticks = static_cast<uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());
    char buf[128];
    std::snprintf(buf, sizeof(buf), "%s-%llx-%llx-%llx", prefix,
                  static_cast<unsigned long long>(n),
                  static_cast<unsigned long long>(r),
                  static_cast<unsigned long long>(ticks));
    return buf;
}
inline bool isValidExchangeTypeName(const std::string &type)
{
    return type == "direct" || type == "fanout" || type == "topic" ||
           type == "headers" || type == "x-consistent-hash" ||
           type == "x-message-deduplication";
}
}
}
}
