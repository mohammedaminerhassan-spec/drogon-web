#include "SimdJsonBridge.h"

#include <simdjson.h>

#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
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
                object[field.key] = std::move(converted);
            }
            out = std::move(object);
            return true;
        }

        case simdjson::dom::element_type::BIGINT:
            return failWith(errorOut, "simdjson bridge: integer out of range");
    }
    return failWith(errorOut, "simdjson bridge: unknown element type");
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

void appendQuotedStringFast(std::string &out,
                            const char *data,
                            size_t len,
                            bool emitUTF8)
{
    bool needsEscape = false;
    for (size_t i = 0; i < len; ++i)
    {
        const auto c = static_cast<unsigned char>(data[i]);
        if (c == '\\' || c == '"' || c < 0x20 || c > 0x7F)
        {
            needsEscape = true;
            break;
        }
    }
    out.push_back('"');
    if (!needsEscape)
    {
        out.append(data, len);
        out.push_back('"');
        return;
    }
    const char *end = data + len;
    for (const char *c = data; c != end; ++c)
    {
        switch (*c)
        {
            case '"':
                out.append("\\\"");
                break;
            case '\\':
                out.append("\\\\");
                break;
            case '\b':
                out.append("\\b");
                break;
            case '\f':
                out.append("\\f");
                break;
            case '\n':
                out.append("\\n");
                break;
            case '\r':
                out.append("\\r");
                break;
            case '\t':
                out.append("\\t");
                break;
            default:
            {
                if (emitUTF8)
                {
                    const auto byte = static_cast<unsigned char>(*c);
                    if (byte < 0x20)
                    {
                        appendHexEscape(out, byte);
                    }
                    else
                    {
                        out.push_back(*c);
                    }
                    break;
                }
                unsigned cp = utf8ToCodepointFast(c, end);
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
            }
            break;
        }
    }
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

void appendDoubleFast(std::string &out,
                      double value,
                      unsigned precision,
                      bool decimalPlaces)
{
    if (!std::isfinite(value))
    {
        if (std::isnan(value))
        {
            out.append("null");
        }
        else if (value < 0)
        {
            out.append("-1e+9999");
        }
        else
        {
            out.append("1e+9999");
        }
        return;
    }
    // Format into a stack buffer first: std::string(64) exceeds the
    // small-string capacity and was allocated on the heap for every
    // finite double. The heap path below remains as the fallback for output
    // that does not fit, and runs the identical formatting steps.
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

    try
    {
        thread_local simdjson::dom::parser parser;

        auto document = parser.parse(
            reinterpret_cast<const uint8_t *>(data), len);
        simdjson::dom::element root;
        const auto error = std::move(document).get(root);
        if (error)
        {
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

bool tryParseJsonFast(std::string_view utf8Json,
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
    const simdjson::padded_string padded(utf8Json.data(), utf8Json.size());
    return tryParseJsonFastPadded(padded.data(),
                                  padded.size(),
                                  out,
                                  errorOut,
                                  options);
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
    try
    {
        thread_local simdjson::dom::parser parser;
        const simdjson::padded_string padded(utf8Json.data(),
                                              utf8Json.size());
        auto document = parser.parse(
            reinterpret_cast<const uint8_t *>(padded.data()), padded.size());
        simdjson::dom::element root;
        const auto error = std::move(document).get(root);
        if (error)
        {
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

JsonValue parseJsonFastToOwn(std::string_view utf8Json,
                             std::string *errorOut,
                             const SimdJsonParseOptions &options)
{
    JsonValue result;
    (void)tryParseJsonFastToOwn(utf8Json, result, errorOut, options);
    return result;
}

unsigned simdjsonBridgeVersion() noexcept
{
    return static_cast<unsigned>(simdjson::SIMDJSON_VERSION_MAJOR) * 10000u +
           static_cast<unsigned>(simdjson::SIMDJSON_VERSION_MINOR) * 100u +
           static_cast<unsigned>(simdjson::SIMDJSON_VERSION_REVISION);
}

}
