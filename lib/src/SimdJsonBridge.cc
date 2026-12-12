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
bool convertElement(const simdjson::dom::element &element,
                    Json::Value &out,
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
            out = Json::Value(Json::nullValue);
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
            out = Json::Value(value);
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
            out = Json::Value(static_cast<Json::Int64>(value));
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
            out = Json::Value(static_cast<Json::UInt64>(value));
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
            out = Json::Value(value);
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
            out = Json::Value(text.data(), text.data() + text.size());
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
            Json::Value array(Json::arrayValue);
            for (const auto child : domArray)
            {
                Json::Value converted;
                if (!convertElement(child,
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
            Json::Value object(Json::objectValue);
            for (const auto field : domObject)
            {
                Json::Value converted;
                if (!convertElement(field.value,
                                    converted,
                                    depth + 1,
                                    count,
                                    options,
                                    errorOut))
                {
                    return false;
                }
                object[Json::String(field.key.data(), field.key.size())] =
                    std::move(converted);
            }
            out = std::move(object);
            return true;
        }
    }
    return failWith(errorOut, "simdjson bridge: unknown element type");
}

// Lax UTF-8 decoding matching the jsoncpp writer: continuation bytes
// are masked to 6 bits without validation; overlong forms, encoded
// surrogates, truncated sequences and lead bytes at or above 0xF8
// decode to U+FFFD. Advances s past the consumed bytes (possibly only
// the lead byte when the sequence is truncated).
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

void appendQuotedStringFast(std::string &out, const char *data, size_t len)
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

void appendDoubleFast(std::string &out, double value)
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
    std::string buffer(64, '\0');
    for (;;)
    {
        const int len = std::snprintf(
            buffer.data(), buffer.size(), "%.*g", 17, value);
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
            ch = '.';  // locale decimal point fix, as jsoncpp does
        }
    }
    const bool hasDotOrExp =
        buffer.find('.') != std::string::npos ||
        buffer.find('e') != std::string::npos;
    out.append(buffer);
    if (!hasDotOrExp)
    {
        out.append(".0");
    }
}

void appendInt64Fast(std::string &out, int64_t value)
{
    char buffer[32];
    const auto result =
        std::to_chars(buffer, buffer + sizeof(buffer), value);
    out.append(buffer, result.ptr);
}

void appendUInt64Fast(std::string &out, uint64_t value)
{
    char buffer[32];
    const auto result =
        std::to_chars(buffer, buffer + sizeof(buffer), value);
    out.append(buffer, result.ptr);
}

void writeValueFast(std::string &out, const Json::Value &value)
{
    switch (value.type())
    {
        case Json::nullValue:
            out.append("null");
            break;
        case Json::intValue:
            appendInt64Fast(out, static_cast<int64_t>(value.asInt64()));
            break;
        case Json::uintValue:
            appendUInt64Fast(out, static_cast<uint64_t>(value.asUInt64()));
            break;
        case Json::realValue:
            appendDoubleFast(out, value.asDouble());
            break;
        case Json::stringValue:
        {
            const std::string &text = value.asString();
            appendQuotedStringFast(out, text.data(), text.size());
            break;
        }
        case Json::booleanValue:
            out.append(value.asBool() ? "true" : "false");
            break;
        case Json::arrayValue:
        {
            out.push_back('[');
            const Json::ArrayIndex size = value.size();
            for (Json::ArrayIndex index = 0; index < size; ++index)
            {
                if (index > 0)
                {
                    out.push_back(',');
                }
                writeValueFast(out, value[index]);
            }
            out.push_back(']');
            break;
        }
        case Json::objectValue:
        {
            const Json::Value::Members members = value.getMemberNames();
            out.push_back('{');
            bool first = true;
            for (const std::string &name : members)
            {
                if (!first)
                {
                    out.push_back(',');
                }
                first = false;
                appendQuotedStringFast(out, name.data(), name.size());
                out.push_back(':');
                writeValueFast(out, value[name]);
            }
            out.push_back('}');
            break;
        }
    }
}

}

bool tryParseJsonFastPadded(const char *data,
                            size_t len,
                            Json::Value &out,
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

        Json::Value converted;
        size_t count = 0;
        if (!convertElement(root,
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
                      Json::Value &out,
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

Json::Value parseJsonFast(std::string_view utf8Json,
                          std::string *errorOut,
                          const SimdJsonParseOptions &options)
{
    Json::Value result;
    (void)tryParseJsonFast(utf8Json, result, errorOut, options);
    return result;
}

void writeJsonFast(const Json::Value &value, std::string &out)
{
    writeValueFast(out, value);
    out.push_back('\n');  // FastWriter terminates the document with LF
}

std::string writeJsonFast(const Json::Value &value)
{
    std::string out;
    writeJsonFast(value, out);
    return out;
}

unsigned simdjsonBridgeVersion() noexcept
{
    return static_cast<unsigned>(simdjson::SIMDJSON_VERSION_MAJOR) * 10000u +
           static_cast<unsigned>(simdjson::SIMDJSON_VERSION_MINOR) * 100u +
           static_cast<unsigned>(simdjson::SIMDJSON_VERSION_REVISION);
}

}
