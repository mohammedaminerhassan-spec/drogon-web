#pragma once
#include <drogon/exports.h>
#include <drogon/JsonValue.h>
#include <drogon/utils/Arena.h>

#include <charconv>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

namespace drogon
{
namespace detail
{
#if defined(__cpp_lib_to_chars) && (__cpp_lib_to_chars >= 201611L)
template <typename T>
inline constexpr bool kJsonHasFloatingToChars =
    requires(char *first, char *last, T value) {
        std::to_chars(first, last, value);
    };
#else
template <typename T>
inline constexpr bool kJsonHasFloatingToChars = false;
#endif
template <typename S>
concept JsonSink = requires(S &sink, const char *data, std::size_t len,
                            std::string_view text) {
    sink.append(data, len);
    sink.append(text);
};
template <JsonSink Sink>
inline void appendJsonChar(Sink &sink, char ch)
{
    sink.append(&ch, 1);
}
class ArenaJsonSink
{
  public:
    explicit ArenaJsonSink(utils::Arena &arena) noexcept : arena_(arena) {}
    void reserveForSize(std::size_t estimate)
    {
        if (estimate == 0 || arenaData_ != nullptr || spilled_ ||
            estimate == (std::numeric_limits<std::size_t>::max)())
        {
            return;
        }
        arenaData_ = static_cast<char *>(
            arena_.allocate(estimate + 1, alignof(char)));
        arenaCapacity_ = estimate;
    }
    void append(const char *data, std::size_t len)
    {
        if (arenaData_ != nullptr && !spilled_)
        {
            if (len <= arenaCapacity_ - arenaLength_)
            {
                if (len > 0)
                {
                    std::memcpy(arenaData_ + arenaLength_, data, len);
                    arenaLength_ += len;
                }
                return;
            }
            buffer_.append(arenaData_, arenaLength_);
            arenaLength_ = 0;
            spilled_ = true;
        }
        buffer_.append(data, len);
    }
    void append(std::string_view text)
    {
        append(text.data(), text.size());
    }
    void append(char ch)
    {
        append(&ch, 1);
    }
    std::size_t size() const noexcept
    {
        return arenaLength_ + buffer_.size();
    }
    void reset() noexcept
    {
        arenaLength_ = 0;
        spilled_ = false;
        buffer_.clear();
    }
    std::string_view finish()
    {
        if (arenaData_ != nullptr && !spilled_)
        {
            arenaData_[arenaLength_] = '\0';
            return std::string_view(arenaData_, arenaLength_);
        }
        return arena_.copyString(buffer_);
    }

  private:
    utils::Arena &arena_;
    char *arenaData_{nullptr};
    std::size_t arenaCapacity_{0};
    std::size_t arenaLength_{0};
    bool spilled_{false};
    std::string buffer_;
};
namespace json_escape_detail
{
inline constexpr std::uint64_t kOnes = 0x0101010101010101ULL;
inline constexpr std::uint64_t kHighs = 0x8080808080808080ULL;
inline bool hasByteLessThan(std::uint64_t w, std::uint64_t n) noexcept
{
    return ((w - kOnes * n) & ~w & kHighs) != 0;
}
inline bool hasByteEqual(std::uint64_t w, std::uint64_t b) noexcept
{
    const std::uint64_t x = w ^ (kOnes * b);
    return ((x - kOnes) & ~x & kHighs) != 0;
}
inline bool needsEscapeWord(std::uint64_t w, bool emitUTF8) noexcept
{
    if (hasByteLessThan(w, 0x20) || hasByteEqual(w, '"') ||
        hasByteEqual(w, '\\'))
    {
        return true;
    }
    return !emitUTF8 && (w & kHighs) != 0;
}
inline unsigned decodeUtf8Codepoint(const char *&s, const char *e) noexcept
{
    const unsigned replacement = 0xFFFD;
    const unsigned firstByte = static_cast<unsigned char>(*s);
    if (firstByte < 0x80)
    {
        return firstByte;
    }
    if (firstByte < 0xE0)
    {
        if (e - s < 2)
        {
            return replacement;
        }
        const unsigned cp =
            ((firstByte & 0x1F) << 6) |
            (static_cast<unsigned char>(s[1]) & 0x3F);
        s += 1;
        return cp < 0x80 ? replacement : cp;
    }
    if (firstByte < 0xF0)
    {
        if (e - s < 3)
        {
            return replacement;
        }
        const unsigned cp =
            ((firstByte & 0x0F) << 12) |
            ((static_cast<unsigned char>(s[1]) & 0x3F) << 6) |
            (static_cast<unsigned char>(s[2]) & 0x3F);
        s += 2;
        if (cp >= 0xD800 && cp <= 0xDFFF)
        {
            return replacement;
        }
        return cp < 0x800 ? replacement : cp;
    }
    if (firstByte < 0xF8)
    {
        if (e - s < 4)
        {
            return replacement;
        }
        const unsigned cp =
            ((firstByte & 0x07) << 18) |
            ((static_cast<unsigned char>(s[1]) & 0x3F) << 12) |
            ((static_cast<unsigned char>(s[2]) & 0x3F) << 6) |
            (static_cast<unsigned char>(s[3]) & 0x3F);
        s += 3;
        return cp < 0x10000 ? replacement : cp;
    }
    return replacement;
}
template <JsonSink Sink>
inline void appendUnicodeEscape(Sink &sink, unsigned cp)
{
    constexpr char hex[] = "0123456789abcdef";
    const char esc[6] = {'\\',
                         'u',
                         hex[(cp >> 12) & 0xf],
                         hex[(cp >> 8) & 0xf],
                         hex[(cp >> 4) & 0xf],
                         hex[cp & 0xf]};
    sink.append(esc, sizeof(esc));
}

template <JsonSink Sink>
inline void appendEscapedByte(Sink &sink, unsigned char c)
{
    switch (c)
    {
        case '"':
            sink.append("\\\"", 2);
            break;
        case '\\':
            sink.append("\\\\", 2);
            break;
        case '\b':
            sink.append("\\b", 2);
            break;
        case '\f':
            sink.append("\\f", 2);
            break;
        case '\n':
            sink.append("\\n", 2);
            break;
        case '\r':
            sink.append("\\r", 2);
            break;
        case '\t':
            sink.append("\\t", 2);
            break;
        default:
            appendUnicodeEscape(sink, c);
            break;
    }
}
}
template <JsonSink Sink>
inline void appendJsonString(Sink &sink,
                             std::string_view text,
                             bool emitUTF8 = true)
{
    appendJsonChar(sink, '"');
    const char *p = text.data();
    const std::size_t n = text.size();
    const char *const end = p + n;
    std::size_t chunkStart = 0;
    const auto flush = [&](std::size_t chunkEnd) {
        if (chunkEnd > chunkStart)
            sink.append(p + chunkStart, chunkEnd - chunkStart);
    };
    using namespace json_escape_detail;
    const auto escapeAt = [&](std::size_t pos, std::size_t &advance) {
        const auto c = static_cast<unsigned char>(p[pos]);
        advance = 1;
        if (c < 0x80)
        {
            flush(pos);
            appendEscapedByte(sink, c);
            chunkStart = pos + 1;
            return;
        }
        if (!emitUTF8)
        {
            flush(pos);
            const char *cursor = p + pos;
            unsigned cp = decodeUtf8Codepoint(cursor, end);
            advance = static_cast<std::size_t>(cursor - (p + pos)) + 1;
            if (cp < 0x20)
            {
                appendUnicodeEscape(sink, cp);
            }
            else if (cp < 0x80)
            {
                appendJsonChar(sink, static_cast<char>(cp));
            }
            else if (cp < 0x10000)
            {
                appendUnicodeEscape(sink, cp);
            }
            else
            {
                cp -= 0x10000;
                appendUnicodeEscape(sink, 0xD800 + ((cp >> 10) & 0x3FF));
                appendUnicodeEscape(sink, 0xDC00 + (cp & 0x3FF));
            }
            chunkStart = pos + advance;
        }
    };
    const auto needsEscapeByte = [&](unsigned char c) {
        return c < 0x20 || c == '"' || c == '\\' ||
               (!emitUTF8 && c >= 0x80);
    };
    std::size_t i = 0;
    while (i + 8 <= n)
    {
        std::uint64_t word = 0;
        std::memcpy(&word, p + i, sizeof(word));
        if (!needsEscapeWord(word, emitUTF8))
        {
            i += 8;
            continue;
        }
        std::size_t k = 0;
        while (k < 8)
        {
            std::size_t advance = 1;
            const auto c = static_cast<unsigned char>(p[i + k]);
            if (needsEscapeByte(c))
            {
                escapeAt(i + k, advance);
            }
            k += advance;
        }
        i += 8;
        if (chunkStart > i)
        {
            i = chunkStart;
        }
    }
    while (i < n)
    {
        std::size_t advance = 1;
        const auto c = static_cast<unsigned char>(p[i]);
        if (needsEscapeByte(c))
        {
            escapeAt(i, advance);
        }
        i += advance;
    }
    flush(n);
    appendJsonChar(sink, '"');
}
inline void stripTrailingDecimalZerosInBuffer(char *buffer,
                                              std::size_t &len,
                                              unsigned precision) noexcept
{
    // Only strip zeros that appear AFTER a decimal point. The previous
    // implementation fell through to a bare decrement whenever the dot
    // guard did not match, which corrupted integer-formatted buffers
    // (precision == 0 fixed formatting emits no dot): "10" became "1" and
    // "0" became "" - empty output is invalid JSON. With a dot present,
    // keep at least one digit after it ("10.00" -> "10.0"), matching the
    // previous precision > 0 behavior.
    (void)precision;
    std::size_t dot = len;
    for (std::size_t i = 0; i < len; ++i)
    {
        if (buffer[i] == '.')
        {
            dot = i;
            break;
        }
    }
    if (dot == len)
        return;  // no decimal point: nothing to strip
    std::size_t end = len;
    // dot + 2 (not dot + 1): keep at least one digit after the point, so
    // "1.00" becomes "1.0", never the invalid "1.".
    while (end > dot + 2 && buffer[end - 1] == '0')
    {
        --end;
    }
    len = end;
}
template <JsonSink Sink, typename T>
inline void appendJsonInteger(Sink &sink, T value)
{
    static_assert(std::is_integral_v<T> && !std::is_same_v<T, bool>,
                  "appendJsonInteger requires a non-bool integral type");
    char buffer[48];
    const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value);
    sink.append(buffer, static_cast<std::size_t>(result.ptr - buffer));
}
template <JsonSink Sink, typename Float>
inline void appendJsonNumber(Sink &sink,
                             Float value,
                             unsigned precision,
                             bool decimalPlaces)
{
    if (!std::isfinite(value))
    {
        sink.append("null", 4);
        return;
    }
    if constexpr (kJsonHasFloatingToChars<Float>)
    {
        if (precision <= 1000)
        {
            char buffer[64];
            std::to_chars_result result;
            if (decimalPlaces)
            {
                result = std::to_chars(buffer,
                                       buffer + sizeof(buffer),
                                       value,
                                       std::chars_format::fixed,
                                       static_cast<int>(precision));
            }
            else if (precision == 17)
            {
                result =
                    std::to_chars(buffer, buffer + sizeof(buffer), value);
            }
            else
            {
                result = std::to_chars(buffer,
                                       buffer + sizeof(buffer),
                                       value,
                                       std::chars_format::general,
                                       static_cast<int>(precision));
            }
            if (result.ec == std::errc{})
            {
                std::size_t len =
                    static_cast<std::size_t>(result.ptr - buffer);
                bool hasDotOrExp = false;
                for (std::size_t i = 0; i < len; ++i)
                {
                    if (buffer[i] == '.' || buffer[i] == 'e' ||
                        buffer[i] == 'E')
                    {
                        hasDotOrExp = true;
                        break;
                    }
                }
                if (decimalPlaces)
                {
                    stripTrailingDecimalZerosInBuffer(buffer, len, precision);
                }
                sink.append(buffer, len);
                if (!decimalPlaces && !hasDotOrExp)
                {
                    sink.append(".0", 2);
                }
                return;
            }
        }
    }
    char stackBuffer[512];
    const int stackLen =
        std::snprintf(stackBuffer,
                      sizeof(stackBuffer),
                      decimalPlaces ? "%.*f" : "%.*g",
                      static_cast<int>(precision),
                      static_cast<double>(value));
    if (stackLen >= 0 &&
        static_cast<std::size_t>(stackLen) + 2 <= sizeof(stackBuffer))
    {
        std::size_t outLen = static_cast<std::size_t>(stackLen);
        bool hasDotOrExp = false;
        for (std::size_t i = 0; i < outLen; ++i)
        {
            char &ch = stackBuffer[i];
            if (ch == ',')
            {
                ch = '.';
            }
            if (ch == '.' || ch == 'e')
            {
                hasDotOrExp = true;
            }
        }
        if (!hasDotOrExp)
        {
            stackBuffer[outLen] = '.';
            stackBuffer[outLen + 1] = '0';
            outLen += 2;
        }
        if (decimalPlaces)
        {
            stripTrailingDecimalZerosInBuffer(stackBuffer, outLen, precision);
        }
        sink.append(stackBuffer, outLen);
        return;
    }
    std::string buffer(64, '\0');
    for (;;)
    {
        const int len =
            std::snprintf(buffer.data(),
                          buffer.size(),
                          decimalPlaces ? "%.*f" : "%.*g",
                          static_cast<int>(precision),
                          static_cast<double>(value));
        if (len < 0)
        {
            return;
        }
        if (static_cast<std::size_t>(len) < buffer.size())
        {
            buffer.resize(static_cast<std::size_t>(len));
            break;
        }
        buffer.resize(static_cast<std::size_t>(len) + 1);
    }
    for (char &ch : buffer)
    {
        if (ch == ',')
        {
            ch = '.';
        }
    }
    const bool hasDotOrExp =
        buffer.find('.') != std::string::npos ||
        buffer.find('e') != std::string::npos;
    if (!hasDotOrExp)
    {
        buffer.append(".0");
    }
    if (decimalPlaces)
    {
        std::size_t bufferLen = buffer.size();
        stripTrailingDecimalZerosInBuffer(buffer.data(), bufferLen, precision);
        buffer.resize(bufferLen);
    }
    sink.append(std::string_view(buffer));
}
template <typename T>
struct JsonSerializeTraits;
template <JsonSink Sink, typename T>
void writeJsonValue(Sink &sink, const T &value);
template <JsonSink Sink>
class JsonObjectBuilder
{
  public:
    explicit JsonObjectBuilder(Sink &sink) noexcept : sink_(sink) {}

    template <typename T>
    void member(std::string_view name, const T &value)
    {
        if (!first_)
            appendJsonChar(sink_, ',');
        first_ = false;
        appendJsonString(sink_, name);
        appendJsonChar(sink_, ':');
        writeJsonValue(sink_, value);
    }
    template <typename T>
    void memberIf(bool condition, std::string_view name, const T &value)
    {
        if (condition)
            member(name, value);
    }

  private:
    Sink &sink_;
    bool first_{true};
};

template <JsonSink Sink, typename F>
inline void writeObject(Sink &sink, F &&writeMembers)
{
    appendJsonChar(sink, '{');
    JsonObjectBuilder<Sink> builder(sink);
    std::forward<F>(writeMembers)(builder);
    appendJsonChar(sink, '}');
}
template <JsonSink Sink, typename Tuple, std::size_t... I>
inline void writeTupleElements(Sink &sink,
                               const Tuple &tuple,
                               std::index_sequence<I...>)
{
    appendJsonChar(sink, '[');
    bool first = true;
    const auto emitOne = [&](const auto &elem) {
        if (!first)
            appendJsonChar(sink, ',');
        first = false;
        writeJsonValue(sink, elem);
    };
    (emitOne(std::get<I>(tuple)), ...);
    appendJsonChar(sink, ']');
}
template <typename T>
concept JsonStringLike =
    std::same_as<std::decay_t<T>, std::string> ||
    std::same_as<std::decay_t<T>, std::string_view> ||
    std::same_as<std::decay_t<T>, const char *> ||
    std::same_as<std::decay_t<T>, char *>;

template <typename T>
concept JsonMapLike =
    requires(const T &t) {
        typename std::decay_t<T>::mapped_type;
        typename std::decay_t<T>::key_type;
        t.begin();
        t.end();
    } && JsonStringLike<typename std::decay_t<T>::key_type>;

template <typename T>
concept JsonRangeLike =
    !JsonStringLike<T> && requires(const T &t) {
        t.begin();
        t.end();
    };

template <typename T>
concept JsonTupleLike =
    !JsonRangeLike<T> && !JsonStringLike<T> && !JsonMapLike<T> &&
    requires { typename std::tuple_size<std::decay_t<T>>; };

template <typename T, typename Sink>
concept HasJsonSerializeTraitsFor = requires(const T &v, Sink &sink) {
    JsonSerializeTraits<std::decay_t<T>>::write(v, sink);
};
template <JsonSink Sink, typename T>
void writeJsonValue(Sink &sink, const T &value)
{
    using U = std::decay_t<T>;
    if constexpr (std::is_same_v<U, std::nullptr_t> ||
                  std::is_same_v<U, std::nullopt_t>)
    {
        sink.append("null", 4);
    }
    else if constexpr (std::is_same_v<U, bool>)
    {
        sink.append(value ? "true" : "false", value ? 4 : 5);
    }
    else if constexpr (std::is_enum_v<U>)
    {
        writeJsonValue(sink, static_cast<std::underlying_type_t<U>>(value));
    }
    else if constexpr (std::is_same_v<U, char>)
    {
        appendJsonString(sink, std::string_view(&value, 1));
    }
    else if constexpr (std::integral<U>)
    {
        appendJsonInteger(sink, value);
    }
    else if constexpr (std::floating_point<U>)
    {
        appendJsonNumber(sink, value, 17, false);
    }
    else if constexpr (JsonStringLike<U>)
    {
        if constexpr (std::is_pointer_v<U>)
        {
            if (value == nullptr)
                sink.append("null", 4);
            else
                appendJsonString(sink, std::string_view(value));
        }
        else
        {
            appendJsonString(sink, std::string_view(value));
        }
    }
    else if constexpr (std::is_array_v<U> &&
                       std::is_same_v<std::remove_extent_t<U>, char>)
    {
        appendJsonString(sink, std::string_view(value));
    }
    else if constexpr (requires { value.has_value(); } &&
                       requires { *value; })
    {
        if (!value.has_value())
            sink.append("null", 4);
        else
            writeJsonValue(sink, *value);
    }
    else if constexpr (HasJsonSerializeTraitsFor<U, Sink>)
    {
        JsonSerializeTraits<U>::write(value, sink);
    }
    else if constexpr (std::is_same_v<U, JsonValue>)
    {
        switch (value.type())
        {
            case JsonValue::Type::Null:
                sink.append("null", 4);
                break;
            case JsonValue::Type::Bool:
            {
                const bool flag = value.asBool();
                sink.append(flag ? "true" : "false", flag ? 4 : 5);
                break;
            }
            case JsonValue::Type::Int:
                writeJsonValue(sink, value.asInt64());
                break;
            case JsonValue::Type::UInt:
                writeJsonValue(sink, value.asUInt64());
                break;
            case JsonValue::Type::Double:
                writeJsonValue(sink, value.asDouble());
                break;
            case JsonValue::Type::String:
                appendJsonString(sink, value.asStringView());
                break;
            case JsonValue::Type::Array:
            {
                appendJsonChar(sink, '[');
                bool first = true;
                for (const JsonValue &elem : value.elements())
                {
                    if (!first)
                        appendJsonChar(sink, ',');
                    first = false;
                    writeJsonValue(sink, elem);
                }
                appendJsonChar(sink, ']');
                break;
            }
            case JsonValue::Type::Object:
            {
                appendJsonChar(sink, '{');
                bool first = true;
                for (const auto &[key, member] : value.members())
                {
                    if (!first)
                        appendJsonChar(sink, ',');
                    first = false;
                    appendJsonString(sink, std::string_view(key));
                    appendJsonChar(sink, ':');
                    writeJsonValue(sink, member);
                }
                appendJsonChar(sink, '}');
                break;
            }
        }
    }
    else if constexpr (JsonMapLike<U>)
    {
        appendJsonChar(sink, '{');
        bool first = true;
        for (const auto &[key, mapped] : value)
        {
            if (!first)
                appendJsonChar(sink, ',');
            first = false;
            appendJsonString(sink, std::string_view(key));
            appendJsonChar(sink, ':');
            writeJsonValue(sink, mapped);
        }
        appendJsonChar(sink, '}');
    }
    else if constexpr (JsonTupleLike<U>)
    {
        writeTupleElements(
            sink,
            value,
            std::make_index_sequence<std::tuple_size_v<U>>{});
    }
    else if constexpr (JsonRangeLike<U>)
    {
        appendJsonChar(sink, '[');
        bool first = true;
        for (const auto &elem : value)
        {
            if (!first)
                appendJsonChar(sink, ',');
            first = false;
            writeJsonValue(sink, elem);
        }
        appendJsonChar(sink, ']');
    }
    else
    {
        static_assert(!sizeof(U),
                      "JsonSerialize: unsupported type; specialize "
                      "drogon::detail::JsonSerializeTraits<T> for structs");
    }
}
}

namespace json
{
template <detail::JsonSink Sink, typename T>
inline std::size_t toJson(Sink &sink, const T &value)
{
    if constexpr (requires { sink.size(); })
    {
        const std::size_t before = sink.size();
        detail::writeJsonValue(sink, value);
        return sink.size() - before;
    }
    else
    {
        detail::writeJsonValue(sink, value);
        return 0;
    }
}
template <typename T>
inline std::string toJsonString(const T &value)
{
    std::string out;
    detail::writeJsonValue(out, value);
    return out;
}
template <typename T>
inline std::string_view toJsonStringThreadLocal(const T &value)
{
    thread_local std::string buffer;
    buffer.clear();
    detail::writeJsonValue(buffer, value);
    if (buffer.capacity() > 1024 * 1024)
    {
        buffer.shrink_to_fit();
    }
    return std::string_view(buffer);
}
}
}
