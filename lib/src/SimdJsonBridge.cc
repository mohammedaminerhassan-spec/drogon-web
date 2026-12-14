#include "SimdJsonBridge.h"

#include <simdjson.h>

#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <utility>

namespace drogon::detail
{
namespace
{

bool failWith(std::string *errorOut, std::string message)
{
    if (errorOut != nullptr)
    {
        *errorOut = std::move(message);
    }
    return false;
}

std::string simdErrorString(simdjson::error_code error)
{
    std::string message{"simdjson error "};
    message.reserve(48);
    message.append(std::to_string(static_cast<int>(error)));
    message.append(": ");
    const char *text = simdjson::error_message(error);
    message.append(text != nullptr ? text : "unknown");
    return message;
}
bool convertElementToOwn(const simdjson::dom::element &element,
                         JsonValue &out,
                         size_t depth,
                         size_t &count,
                         const SimdJsonParseOptions &options,
                         std::string *errorOut)
{
    if (++count > options.maxElements)
    {
        return failWith(errorOut, "simdjson bridge: element count limit exceeded");
    }
    if (depth > options.maxDepth)
    {
        return failWith(errorOut, "simdjson bridge: depth limit exceeded");
    }

    switch (element.type())
    {
        case simdjson::dom::element_type::NULL_VALUE:
            out = JsonValue();
            return true;

        case simdjson::dom::element_type::BOOL:
        {
            auto result = element.get_bool();
            bool value = false;
            const auto error = std::move(result).get(value);
            if (error)
            {
                return failWith(errorOut, simdErrorString(error));
            }
            out = JsonValue(value);
            return true;
        }

        case simdjson::dom::element_type::INT64:
        {
            auto result = element.get_int64();
            int64_t value = 0;
            const auto error = std::move(result).get(value);
            if (error)
            {
                return failWith(errorOut, simdErrorString(error));
            }
            out = JsonValue(value);
            return true;
        }

        case simdjson::dom::element_type::UINT64:
        {
            auto result = element.get_uint64();
            uint64_t value = 0;
            const auto error = std::move(result).get(value);
            if (error)
            {
                return failWith(errorOut, simdErrorString(error));
            }
            out = JsonValue(value);
            return true;
        }

        case simdjson::dom::element_type::DOUBLE:
        {
            auto result = element.get_double();
            double value = 0.0;
            const auto error = std::move(result).get(value);
            if (error)
            {
                return failWith(errorOut, simdErrorString(error));
            }
            out = JsonValue(value);
            return true;
        }

        case simdjson::dom::element_type::STRING:
        {
            auto result = element.get_string();
            std::string_view text;
            const auto error = std::move(result).get(text);
            if (error)
            {
                return failWith(errorOut, simdErrorString(error));
            }
            out = JsonValue(text);
            return true;
        }

        case simdjson::dom::element_type::ARRAY:
        {
            auto result = element.get_array();
            simdjson::dom::array domArray;
            const auto error = std::move(result).get(domArray);
            if (error)
            {
                return failWith(errorOut, simdErrorString(error));
            }
            JsonValue array(JsonValue::Type::Array);
            array.reserveArray(domArray.size());
            for (const auto child : domArray)
            {
                JsonValue converted;
                if (!convertElementToOwn(child,
                                         converted,
                                         depth + 1,
                                         count,
                                         options,
                                         errorOut))
                {
                    return false;
                }
                array.append(std::move(converted));
            }
            out = std::move(array);
            return true;
        }

        case simdjson::dom::element_type::OBJECT:
        {
            auto result = element.get_object();
            simdjson::dom::object domObject;
            const auto error = std::move(result).get(domObject);
            if (error)
            {
                return failWith(errorOut, simdErrorString(error));
            }
            JsonValue object(JsonValue::Type::Object);
            for (const auto field : domObject)
            {
                JsonValue converted;
                if (!convertElementToOwn(field.value,
                                         converted,
                                         depth + 1,
                                         count,
                                         options,
                                         errorOut))
                {
                    return false;
                }
                object.insertOrAssign(field.key, std::move(converted));
            }
            out = std::move(object);
            return true;
        }

        case simdjson::dom::element_type::BIGINT:
        {
            if (!options.bigintAsDouble)
            {
                return failWith(errorOut,
                                "simdjson bridge: integer out of range");
            }
            // Degrade lossily to double (serde_json-compatible) instead
            // of failing the whole document for one out-of-range int.
            // get_double() rejects BIGINT tape entries; get_bigint()
            // returns the raw digit string to convert from.
            std::string_view digits;
            const auto error = element.get_bigint().get(digits);
            if (error)
            {
                return failWith(errorOut, simdErrorString(error));
            }
            const std::string digitsText(digits);
            char *end = nullptr;
            const double value = std::strtod(digitsText.c_str(), &end);
            if (end == digitsText.c_str())
            {
                return failWith(errorOut,
                                "simdjson bridge: integer out of range");
            }
            out = JsonValue(value);
            return true;
        }
    }
    return failWith(errorOut, "simdjson bridge: unknown element type");
}
simdjson::dom::parser &threadLocalParser()
{
    thread_local simdjson::dom::parser parser;
    return parser;
}

bool parseOnDemandToOwn(simdjson::padded_string_view view,
                        JsonValue &out,
                        std::string *errorOut,
                        const SimdJsonParseOptions &options);

bool parseDomToOwn(simdjson::padded_string_view view,
                   JsonValue &out,
                   std::string *errorOut,
                   const SimdJsonParseOptions &options)
{
    try
    {
        // Grow the thread-local parser only when the input exceeds its
        // retained capacity (allocate() reallocates on any size change,
        // so calling it per parse would thrash). Depth is applied here
        // too so the parser itself enforces the configured bound.
        auto &parser = threadLocalParser();
        if (view.size() > parser.capacity())
        {
            const size_t depthForAllocate =
                options.maxDepth < 1024 ? options.maxDepth : 1024;
            const auto allocError =
                parser.allocate(view.size(), depthForAllocate);
            if (allocError)
            {
                return failWith(errorOut, simdErrorString(allocError));
            }
        }
        auto document = parser.parse(view);
        simdjson::dom::element root;
        const auto error = std::move(document).get(root);
        if (error)
        {
            // simdjson stage-2 rejects BIGINT integers at parse time;
            // when degradation is enabled, retry through On-Demand,
            // which can hand us the raw token for a lossy double.
            if (error == simdjson::BIGINT_ERROR && options.bigintAsDouble)
            {
                return parseOnDemandToOwn(view, out, errorOut, options);
            }
            return failWith(errorOut, simdErrorString(error));
        }
        JsonValue converted;
        size_t count = 0;
        if (!convertElementToOwn(root,
                                 converted,
                                 0,
                                 count,
                                 options,
                                 errorOut))
        {
            return false;
        }
        out = std::move(converted);
        return true;
    }
    catch (const std::exception &ex)
    {
        return failWith(errorOut,
                        std::string{"simdjson bridge: "} + ex.what());
    }
}

simdjson::ondemand::parser &threadLocalOnDemandParser()
{
    thread_local simdjson::ondemand::parser parser;
    return parser;
}
bool convertValueToOwn(simdjson::ondemand::value &value,
                       JsonValue &out,
                       size_t depth,
                       size_t &count,
                       const SimdJsonParseOptions &options,
                       std::string *errorOut)
{
    if (++count > options.maxElements)
    {
        return failWith(errorOut, "simdjson bridge: element count limit exceeded");
    }
    if (depth > options.maxDepth)
    {
        return failWith(errorOut, "simdjson bridge: depth limit exceeded");
    }

    simdjson::ondemand::json_type type{};
    const auto typeError = value.type().get(type);
    if (typeError)
    {
        return failWith(errorOut, simdErrorString(typeError));
    }

    switch (type)
    {
        case simdjson::ondemand::json_type::null:
        {
            bool isNull = false;
            const auto error = value.is_null().get(isNull);
            if (error)
            {
                return failWith(errorOut, simdErrorString(error));
            }
            out = JsonValue();
            return true;
        }

        case simdjson::ondemand::json_type::boolean:
        {
            bool flag = false;
            const auto error = value.get_bool().get(flag);
            if (error)
            {
                return failWith(errorOut, simdErrorString(error));
            }
            out = JsonValue(flag);
            return true;
        }

        case simdjson::ondemand::json_type::number:
        {
            // Capture the raw token before get_number(): after a
            // BIGINT_ERROR the iterator state no longer reliably peeks
            // the original token. raw_json_token() is a non-consuming
            // peek at the current token.
            const std::string_view rawToken = value.raw_json_token();
            simdjson::ondemand::number number{};
            const auto error = value.get_number().get(number);
            if (error)
            {
                if (error == simdjson::BIGINT_ERROR)
                {
                    if (!options.bigintAsDouble)
                    {
                        return failWith(
                            errorOut,
                            "simdjson bridge: integer out of range");
                    }
                    // Degrade lossily to double via the raw token,
                    // mirroring the DOM path. ondemand::value's
                    // raw_json_token() returns the view directly.
                    const std::string_view token = rawToken;
                    if (token.empty())
                    {
                        return failWith(
                            errorOut,
                            "simdjson bridge: integer out of range");
                    }
                    const std::string tokenText(token);
                    char *end = nullptr;
                    const double parsed =
                        std::strtod(tokenText.c_str(), &end);
                    if (end == tokenText.c_str())
                    {
                        return failWith(
                            errorOut,
                            "simdjson bridge: integer out of range");
                    }
                    out = JsonValue(parsed);
                    return true;
                }
                return failWith(errorOut, simdErrorString(error));
            }
            switch (number.get_number_type())
            {
                case simdjson::ondemand::number_type::signed_integer:
                    out = JsonValue(number.get_int64());
                    return true;
                case simdjson::ondemand::number_type::unsigned_integer:
                    out = JsonValue(number.get_uint64());
                    return true;
                case simdjson::ondemand::number_type::floating_point_number:
                    out = JsonValue(number.get_double());
                    return true;
                default:
                    return failWith(errorOut,
                                    "simdjson bridge: integer out of range");
            }
        }

        case simdjson::ondemand::json_type::string:
        {
            std::string_view text;
            const auto error = value.get_string().get(text);
            if (error)
            {
                return failWith(errorOut, simdErrorString(error));
            }
            out = JsonValue(text);
            return true;
        }

        case simdjson::ondemand::json_type::array:
        {
            auto arrayResult = value.get_array();
            simdjson::ondemand::array odArray;
            const auto arrayError = std::move(arrayResult).get(odArray);
            if (arrayError)
            {
                return failWith(errorOut, simdErrorString(arrayError));
            }
            JsonValue array(JsonValue::Type::Array);
            auto beginResult = odArray.begin();
            simdjson::ondemand::array_iterator it{};
            const auto beginError = std::move(beginResult).get(it);
            if (beginError)
            {
                return failWith(errorOut, simdErrorString(beginError));
            }
            auto endResult = odArray.end();
            simdjson::ondemand::array_iterator endIt{};
            const auto endError = std::move(endResult).get(endIt);
            if (endError)
            {
                return failWith(errorOut, simdErrorString(endError));
            }
            for (; it != endIt; ++it)
            {
                auto elemResult = *it;
                simdjson::ondemand::value elem{};
                const auto elemError = std::move(elemResult).get(elem);
                if (elemError)
                {
                    return failWith(errorOut, simdErrorString(elemError));
                }
                JsonValue converted;
                if (!convertValueToOwn(elem,
                                       converted,
                                       depth + 1,
                                       count,
                                       options,
                                       errorOut))
                {
                    return false;
                }
                array.append(std::move(converted));
            }
            out = std::move(array);
            return true;
        }

        case simdjson::ondemand::json_type::object:
        {
            auto objectResult = value.get_object();
            simdjson::ondemand::object odObject;
            const auto objectError = std::move(objectResult).get(odObject);
            if (objectError)
            {
                return failWith(errorOut, simdErrorString(objectError));
            }
            JsonValue object(JsonValue::Type::Object);
            auto beginResult = odObject.begin();
            simdjson::ondemand::object_iterator it{};
            const auto beginError = std::move(beginResult).get(it);
            if (beginError)
            {
                return failWith(errorOut, simdErrorString(beginError));
            }
            auto endResult = odObject.end();
            simdjson::ondemand::object_iterator endIt{};
            const auto endError = std::move(endResult).get(endIt);
            if (endError)
            {
                return failWith(errorOut, simdErrorString(endError));
            }
            for (; it != endIt; ++it)
            {
                auto fieldResult = *it;
                std::string_view key;
                const auto keyError = fieldResult.unescaped_key().get(key);
                if (keyError)
                {
                    return failWith(errorOut, simdErrorString(keyError));
                }
                simdjson::ondemand::value fieldValue{};
                const auto valueError = fieldResult.value().get(fieldValue);
                if (valueError)
                {
                    return failWith(errorOut, simdErrorString(valueError));
                }
                JsonValue converted;
                if (!convertValueToOwn(fieldValue,
                                       converted,
                                       depth + 1,
                                       count,
                                       options,
                                       errorOut))
                {
                    return false;
                }
                object.insertOrAssign(key, std::move(converted));
            }
            out = std::move(object);
            return true;
        }

        default:
            return failWith(errorOut, "simdjson bridge: unknown element type");
    }
}

bool parseOnDemandToOwn(simdjson::padded_string_view view,
                        JsonValue &out,
                        std::string *errorOut,
                        const SimdJsonParseOptions &options)
{
    try
    {
        auto documentResult = threadLocalOnDemandParser().iterate(view);
        simdjson::ondemand::document document;
        const auto documentError =
            std::move(documentResult).get(document);
        if (documentError)
        {
            return failWith(errorOut, simdErrorString(documentError));
        }
        auto valueResult = document.get_value();
        simdjson::ondemand::value root{};
        const auto valueError = std::move(valueResult).get(root);
        if (valueError == simdjson::SCALAR_DOCUMENT_AS_VALUE)
        {
            // Scalar roots (number/bool/null/string) cannot be obtained
            // as a value; read them straight from the document.
            simdjson::ondemand::json_type dtype{};
            const auto typeError = document.type().get(dtype);
            if (typeError)
            {
                return failWith(errorOut, simdErrorString(typeError));
            }
            switch (dtype)
            {
                case simdjson::ondemand::json_type::null:
                    out = JsonValue();
                    return true;
                case simdjson::ondemand::json_type::boolean:
                {
                    bool flag = false;
                    const auto err = document.get_bool().get(flag);
                    if (err)
                    {
                        return failWith(errorOut, simdErrorString(err));
                    }
                    out = JsonValue(flag);
                    return true;
                }
                case simdjson::ondemand::json_type::string:
                {
                    std::string_view text;
                    const auto err = document.get_string().get(text);
                    if (err)
                    {
                        return failWith(errorOut, simdErrorString(err));
                    }
                    out = JsonValue(text);
                    return true;
                }
                case simdjson::ondemand::json_type::number:
                {
                    std::string_view token;
                    const auto tokenError =
                        document.raw_json_token().get(token);
                    simdjson::ondemand::number number{};
                    const auto err = document.get_number().get(number);
                    if (!err)
                    {
                        switch (number.get_number_type())
                        {
                            case simdjson::ondemand::number_type::
                                signed_integer:
                                out = JsonValue(number.get_int64());
                                return true;
                            case simdjson::ondemand::number_type::
                                unsigned_integer:
                                out = JsonValue(number.get_uint64());
                                return true;
                            case simdjson::ondemand::number_type::
                                floating_point_number:
                                out = JsonValue(number.get_double());
                                return true;
                            default:
                                break;
                        }
                    }
                    if (err == simdjson::BIGINT_ERROR &&
                        options.bigintAsDouble && !tokenError &&
                        !token.empty())
                    {
                        const std::string tokenText(token);
                        char *end = nullptr;
                        const double parsed =
                            std::strtod(tokenText.c_str(), &end);
                        if (end != tokenText.c_str())
                        {
                            out = JsonValue(parsed);
                            return true;
                        }
                    }
                    return failWith(errorOut,
                                    simdErrorString(err ? err
                                                        : tokenError));
                }
                default:
                    return failWith(errorOut,
                                    simdErrorString(valueError));
            }
        }
        if (valueError)
        {
            return failWith(errorOut, simdErrorString(valueError));
        }
        JsonValue converted;
        size_t count = 0;
        if (!convertValueToOwn(root,
                               converted,
                               0,
                               count,
                               options,
                               errorOut))
        {
            return false;
        }
        const auto validateError = document.validate();
        if (validateError)
        {
            return failWith(errorOut, simdErrorString(validateError));
        }
        out = std::move(converted);
        return true;
    }
    catch (const std::exception &ex)
    {
        return failWith(errorOut,
                        std::string{"simdjson bridge: "} + ex.what());
    }
}

unsigned utf8ToCodepointFast(const char *&s, const char *e)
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

void appendHexEscape(std::string &out, unsigned cp)
{
    static constexpr char hex[] = "0123456789abcdef";
    out.push_back('\\');
    out.push_back('u');
    out.push_back(hex[(cp >> 12) & 0xF]);
    out.push_back(hex[(cp >> 8) & 0xF]);
    out.push_back(hex[(cp >> 4) & 0xF]);
    out.push_back(hex[cp & 0xF]);
}

constexpr std::uint64_t kSwarOnes = 0x0101010101010101ULL;
constexpr std::uint64_t kSwarHighs = 0x8080808080808080ULL;

inline bool wordHasByteLessThan(std::uint64_t word, std::uint64_t limit) noexcept
{
    return ((word - kSwarOnes * limit) & ~word & kSwarHighs) != 0;
}

inline bool wordHasByteEqual(std::uint64_t word, std::uint64_t byte) noexcept
{
    const std::uint64_t xored = word ^ (kSwarOnes * byte);
    return ((xored - kSwarOnes) & ~xored & kSwarHighs) != 0;
}
inline bool wordNeedsEscape(std::uint64_t word, bool emitUTF8) noexcept
{
    if (wordHasByteLessThan(word, 0x20) || wordHasByteEqual(word, '"') ||
        wordHasByteEqual(word, '\\'))
    {
        return true;
    }
    return !emitUTF8 && (word & kSwarHighs) != 0;
}
void appendQuotedStringFast(std::string &out,
                            const char *data,
                            size_t len,
                            bool emitUTF8)
{
    out.push_back('"');
    if (len == 0)
    {
        out.push_back('"');
        return;
    }
    const char *end = data + len;
    std::size_t chunkStart = 0;
    const auto flushChunk = [&](std::size_t chunkEnd) {
        if (chunkEnd > chunkStart)
        {
            out.append(data + chunkStart, chunkEnd - chunkStart);
        }
    };
    const auto escapeAt = [&](std::size_t pos, std::size_t &advance) {
        const auto c = static_cast<unsigned char>(data[pos]);
        switch (c)
        {
            case '"':
                flushChunk(pos);
                out.append("\\\"", 2);
                chunkStart = pos + 1;
                advance = 1;
                break;
            case '\\':
                flushChunk(pos);
                out.append("\\\\", 2);
                chunkStart = pos + 1;
                advance = 1;
                break;
            case '\b':
                flushChunk(pos);
                out.append("\\b", 2);
                chunkStart = pos + 1;
                advance = 1;
                break;
            case '\f':
                flushChunk(pos);
                out.append("\\f", 2);
                chunkStart = pos + 1;
                advance = 1;
                break;
            case '\n':
                flushChunk(pos);
                out.append("\\n", 2);
                chunkStart = pos + 1;
                advance = 1;
                break;
            case '\r':
                flushChunk(pos);
                out.append("\\r", 2);
                chunkStart = pos + 1;
                advance = 1;
                break;
            case '\t':
                flushChunk(pos);
                out.append("\\t", 2);
                chunkStart = pos + 1;
                advance = 1;
                break;
            default:
            {
                advance = 1;
                if (c < 0x20)
                {
                    flushChunk(pos);
                    appendHexEscape(out, c);
                    chunkStart = pos + 1;
                }
                else if (c >= 0x80 && !emitUTF8)
                {
                    flushChunk(pos);
                    const char *cursor = data + pos;
                    unsigned cp = utf8ToCodepointFast(cursor, end);
                    advance = static_cast<std::size_t>(cursor - (data + pos)) + 1;
                    if (cp < 0x20)
                    {
                        appendHexEscape(out, cp);
                    }
                    else if (cp < 0x80)
                    {
                        out.push_back(static_cast<char>(cp));
                    }
                    else if (cp < 0x10000)
                    {
                        appendHexEscape(out, cp);
                    }
                    else
                    {
                        cp -= 0x10000;
                        appendHexEscape(out, 0xD800 + ((cp >> 10) & 0x3FF));
                        appendHexEscape(out, 0xDC00 + (cp & 0x3FF));
                    }
                    chunkStart = pos + advance;
                }
            }
            break;
        }
    };
    const auto needsEscapeByte = [&](unsigned char c) {
        return c < 0x20 || c == '"' || c == '\\' ||
               (!emitUTF8 && c >= 0x80);
    };
    std::size_t i = 0;
    while (i + 8 <= len)
    {
        std::uint64_t word = 0;
        std::memcpy(&word, data + i, sizeof(word));
        if (!wordNeedsEscape(word, emitUTF8))
        {
            i += 8;
            continue;
        }
        std::size_t k = 0;
        while (k < 8)
        {
            std::size_t advance = 1;
            const auto c = static_cast<unsigned char>(data[i + k]);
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
    while (i < len)
    {
        std::size_t advance = 1;
        const auto c = static_cast<unsigned char>(data[i]);
        if (needsEscapeByte(c))
        {
            escapeAt(i, advance);
        }
        i += advance;
    }
    flushChunk(len);
    out.push_back('"');
}
void stripTrailingDecimalZeros(std::string &buffer, unsigned precision)
{
    size_t end = buffer.size();
    while (end > 0 && buffer[end - 1] == '0')
    {
        if (end >= 2 && end - 2 > 0 && buffer[end - 2] == '.')
        {
            if (precision > 0)
            {
                break;
            }
            end -= 2;
            break;
        }
        --end;
    }
    buffer.resize(end);
}

#if defined(__cpp_lib_to_chars) && (__cpp_lib_to_chars >= 201611L)
template <typename Float>
inline constexpr bool kHasFloatingToChars =
    requires(char *first, char *last, Float value) {
        std::to_chars(first, last, value);
    };
#else
template <typename Float>
inline constexpr bool kHasFloatingToChars = false;
#endif

template <typename Float>
void appendDoubleFastImpl(std::string &out,
                          Float value,
                          unsigned precision,
                          bool decimalPlaces)
{
    if (!std::isfinite(value))
    {
        // One policy everywhere (matches JsonSerialize): non-finite
        // doubles have no JSON representation and serialize as null,
        // never as sentinel exponents like 1e+9999.
        out.append("null");
        return;
    }
    if constexpr (kHasFloatingToChars<Float>)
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
                result = std::to_chars(buffer, buffer + sizeof(buffer), value);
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
                // Type preservation: shortest round-trip formatting of
                // 1.0 is "1", which would re-parse as an integer. In
                // non-decimal mode append ".0" when the text carries no
                // fraction or exponent marker.
                bool hasDotOrExp = false;
                for (size_t i = 0; i < len; ++i)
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
                    std::size_t end = len;
                    while (end > 0 && buffer[end - 1] == '0')
                    {
                        if (end >= 2 && end - 2 > 0 && buffer[end - 2] == '.')
                        {
                            if (precision > 0)
                            {
                                break;
                            }
                            end -= 2;
                            break;
                        }
                        --end;
                    }
                    len = end;
                }
                out.append(buffer, len);
                if (!decimalPlaces && !hasDotOrExp)
                {
                    out.append(".0");
                }
                return;
            }
        }
    }
    char stackBuffer[512];
    const int stackLen = std::snprintf(stackBuffer,
                                       sizeof(stackBuffer),
                                       decimalPlaces ? "%.*f" : "%.*g",
                                       precision,
                                       value);
    if (stackLen >= 0 &&
        static_cast<size_t>(stackLen) + 2 <= sizeof(stackBuffer))
    {
        size_t outLen = static_cast<size_t>(stackLen);
        bool hasDotOrExp = false;
        for (size_t i = 0; i < outLen; ++i)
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
            size_t end = outLen;
            while (end > 0 && stackBuffer[end - 1] == '0')
            {
                if (end >= 2 && end - 2 > 0 && stackBuffer[end - 2] == '.')
                {
                    if (precision > 0)
                    {
                        break;
                    }
                    end -= 2;
                    break;
                }
                --end;
            }
            outLen = end;
        }
        out.append(stackBuffer, outLen);
        return;
    }
    std::string buffer(64, '\0');
    for (;;)
    {
        const int len = std::snprintf(buffer.data(),
                                      buffer.size(),
                                      decimalPlaces ? "%.*f" : "%.*g",
                                      precision,
                                      value);
        if (len < 0)
        {
            return;
        }
        if (static_cast<size_t>(len) < buffer.size())
        {
            buffer.resize(static_cast<size_t>(len));
            break;
        }
        buffer.resize(static_cast<size_t>(len) + 1);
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
        stripTrailingDecimalZeros(buffer, precision);
    }
    out.append(buffer);
}

void appendDoubleFast(std::string &out,
                      double value,
                      unsigned precision,
                      bool decimalPlaces)
{
    appendDoubleFastImpl<double>(out, value, precision, decimalPlaces);
}

}

bool tryParseJsonFastPadded(const char *data,
                            size_t len,
                            JsonValue &out,
                            std::string *errorOut,
                            const SimdJsonParseOptions &options)
{
    if (errorOut != nullptr)
    {
        errorOut->clear();
    }
    if (data == nullptr || len == 0)
    {
        return failWith(errorOut, "simdjson bridge: empty JSON input");
    }
    return tryParseJsonFastToOwn(std::string_view(data, len),
                                 out,
                                 errorOut,
                                 options);
}

bool tryParseJsonFast(std::string_view utf8Json,
                      JsonValue &out,
                      std::string *errorOut,
                      const SimdJsonParseOptions &options)
{
    return tryParseJsonFastToOwn(utf8Json, out, errorOut, options);
}

JsonValue parseJsonFast(std::string_view utf8Json,
                          std::string *errorOut,
                          const SimdJsonParseOptions &options)
{
    JsonValue result;
    (void)tryParseJsonFast(utf8Json, result, errorOut, options);
    return result;
}

void writeJsonFast(const JsonValue &value, std::string &out)
{
    value.writeToString(out, JsonValueWriteOptions::fastWriterDefaults());
}

std::string writeJsonFast(const JsonValue &value)
{
    std::string out;
    writeJsonFast(value, out);
    return out;
}

void appendJsonDouble(std::string &out,
                      double value,
                      unsigned precision,
                      bool decimalPlaces)
{
    appendDoubleFast(out, value, precision, decimalPlaces);
}

void appendJsonQuotedString(std::string &out,
                            const char *data,
                            size_t len,
                            bool emitUTF8)
{
    appendQuotedStringFast(out, data, len, emitUTF8);
}

bool tryParseJsonFastToOwn(std::string_view utf8Json,
                           JsonValue &out,
                           std::string *errorOut,
                           const SimdJsonParseOptions &options)
{
    if (errorOut != nullptr)
    {
        errorOut->clear();
    }
    if (utf8Json.empty())
    {
        return failWith(errorOut, "simdjson bridge: empty JSON input");
    }
    if (utf8Json.size() > options.maxBytes)
    {
        return failWith(errorOut, "simdjson bridge: input size limit exceeded");
    }
    const simdjson::padded_input input(utf8Json);
    return parseDomToOwn(static_cast<simdjson::padded_string_view>(input),
                         out,
                         errorOut,
                         options);
}

JsonValue parseJsonFastToOwn(std::string_view utf8Json,
                             std::string *errorOut,
                             const SimdJsonParseOptions &options)
{
    JsonValue result;
    (void)tryParseJsonFastToOwn(utf8Json, result, errorOut, options);
    return result;
}

bool tryParseJsonFastOnDemand(std::string_view utf8Json,
                              JsonValue &out,
                              std::string *errorOut,
                              const SimdJsonParseOptions &options)
{
    if (errorOut != nullptr)
    {
        errorOut->clear();
    }
    if (utf8Json.empty())
    {
        return failWith(errorOut, "simdjson bridge: empty JSON input");
    }
    if (utf8Json.size() > options.maxBytes)
    {
        return failWith(errorOut, "simdjson bridge: input size limit exceeded");
    }
    const simdjson::padded_input input(utf8Json);
    return parseOnDemandToOwn(static_cast<simdjson::padded_string_view>(input),
                              out,
                              errorOut,
                              options);
}

unsigned simdjsonBridgeVersion() noexcept
{
    return static_cast<unsigned>(simdjson::SIMDJSON_VERSION_MAJOR) * 10000u +
           static_cast<unsigned>(simdjson::SIMDJSON_VERSION_MINOR) * 100u +
           static_cast<unsigned>(simdjson::SIMDJSON_VERSION_REVISION);
}

}
