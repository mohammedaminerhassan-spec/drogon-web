#include "SimdJsonBridge.h"

#include <simdjson.h>

#include <drogon/utils/JsonSerialize.h>

#include <cstdint>
#include <cstdlib>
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
struct ThreadLocalDomParserState
{
    simdjson::dom::parser parser;
    std::size_t allocatedDepth{0};
};
ThreadLocalDomParserState &threadLocalDomParserState()
{
    thread_local ThreadLocalDomParserState state;
    return state;
}
template <typename TrimFn>
struct ParserTrimGuard
{
    TrimFn trimFn;
    const SimdJsonParseOptions &options;
    ParserTrimGuard(TrimFn fn, const SimdJsonParseOptions &opts) noexcept
        : trimFn(fn), options(opts)
    {
    }
    ParserTrimGuard(const ParserTrimGuard &) = delete;
    ParserTrimGuard &operator=(const ParserTrimGuard &) = delete;
    ~ParserTrimGuard()
    {
        try
        {
            trimFn(options);
        }
        catch (...)
        {
        }
    }
};
std::size_t requiredParserDepth(const SimdJsonParseOptions &options)
{
    std::size_t depth = options.maxDepth;
    if (depth == 0)
    {
        depth = 1;
    }
    return depth < 1024 ? depth : 1024;
}
// Grow-only: capacity and allocated depth never shrink during reuse.
// Shrinking allocated depth would make a later deeper parse fail inside
// simdjson even when its options allow that depth.
bool ensureDomParserCapacity(size_t viewSize,
                             const SimdJsonParseOptions &options,
                             std::string *errorOut)
{
    auto &state = threadLocalDomParserState();
    const std::size_t requiredDepth = requiredParserDepth(options);
    if (state.parser.capacity() >= viewSize &&
        state.allocatedDepth >= requiredDepth)
    {
        return true;
    }
    const std::size_t newCapacity =
        state.parser.capacity() > viewSize ? state.parser.capacity()
                                           : viewSize;
    const std::size_t newDepth = state.allocatedDepth > requiredDepth
                                     ? state.allocatedDepth
                                     : requiredDepth;
    const auto allocError = state.parser.allocate(newCapacity, newDepth);
    if (allocError)
    {
        return failWith(errorOut, simdErrorString(allocError));
    }
    state.allocatedDepth = newDepth;
    return true;
}
void trimDomParser(const SimdJsonParseOptions &options)
{
    auto &state = threadLocalDomParserState();
    const std::size_t ceiling = options.maxRetainedBytes;
    if (ceiling == 0 || state.parser.capacity() <= ceiling)
    {
        return;
    }
    state.parser = simdjson::dom::parser();
    state.allocatedDepth = 0;
    const std::size_t warmDepth = requiredParserDepth(options);
    if (state.parser.allocate(ceiling, warmDepth) == simdjson::SUCCESS)
    {
        state.allocatedDepth = warmDepth;
    }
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
        // Declared first so the guard runs last, after the document
        // produced below has been destroyed.
        [[maybe_unused]] const ParserTrimGuard trimGuard(trimDomParser,
                                                         options);
        auto &state = threadLocalDomParserState();
        if (!ensureDomParserCapacity(view.size(), options, errorOut))
        {
            return false;
        }
        auto document = state.parser.parse(view);
        simdjson::dom::element root;
        const auto error = std::move(document).get(root);
        if (error)
        {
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

struct ThreadLocalOnDemandParserState
{
    simdjson::ondemand::parser parser;
    std::size_t allocatedDepth{0};
};
ThreadLocalOnDemandParserState &threadLocalOnDemandParserState()
{
    thread_local ThreadLocalOnDemandParserState state;
    return state;
}
bool ensureOnDemandParserCapacity(size_t viewSize,
                                  const SimdJsonParseOptions &options,
                                  std::string *errorOut)
{
    auto &state = threadLocalOnDemandParserState();
    const std::size_t requiredDepth = requiredParserDepth(options);
    if (state.parser.capacity() >= viewSize &&
        state.allocatedDepth >= requiredDepth)
    {
        return true;
    }
    const std::size_t newCapacity =
        state.parser.capacity() > viewSize ? state.parser.capacity()
                                           : viewSize;
    const std::size_t newDepth = state.allocatedDepth > requiredDepth
                                     ? state.allocatedDepth
                                     : requiredDepth;
    const auto allocError = state.parser.allocate(newCapacity, newDepth);
    if (allocError)
    {
        return failWith(errorOut, simdErrorString(allocError));
    }
    state.allocatedDepth = newDepth;
    return true;
}
// On-Demand allocate() never shrinks an existing buffer, so trimming
// replaces the parser object and warms it back up to the ceiling.
void trimOnDemandParser(const SimdJsonParseOptions &options)
{
    auto &state = threadLocalOnDemandParserState();
    const std::size_t ceiling = options.maxRetainedBytes;
    if (ceiling == 0 || state.parser.capacity() <= ceiling)
    {
        return;
    }
    state.parser = simdjson::ondemand::parser();
    state.allocatedDepth = 0;
    const std::size_t warmDepth = requiredParserDepth(options);
    if (state.parser.allocate(ceiling, warmDepth) == simdjson::SUCCESS)
    {
        state.allocatedDepth = warmDepth;
    }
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
        // Declared first so the guard runs last, after the document
        // produced below has been destroyed.
        [[maybe_unused]] const ParserTrimGuard trimGuard(
            trimOnDemandParser, options);
        auto &state = threadLocalOnDemandParserState();
        if (!ensureOnDemandParserCapacity(view.size(), options, errorOut))
        {
            return false;
        }
        auto documentResult = state.parser.iterate(view);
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
    appendJsonNumber(out, value, precision, decimalPlaces);
}

void appendJsonQuotedString(std::string &out,
                            const char *data,
                            size_t len,
                            bool emitUTF8)
{
    appendJsonString(out, std::string_view(data, len), emitUTF8);
}

void appendJsonInt64(std::string &out, int64_t value)
{
    appendJsonInteger(out, value);
}

void appendJsonUInt64(std::string &out, uint64_t value)
{
    appendJsonInteger(out, value);
}

std::size_t simdjsonDomParserRetainedCapacity() noexcept
{
    return threadLocalDomParserState().parser.capacity();
}

std::size_t simdjsonOnDemandParserRetainedCapacity() noexcept
{
    return threadLocalOnDemandParserState().parser.capacity();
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
    // Always materialize a padded copy. padded_input(string_view) may
    // return a view into the caller buffer when its page-based padding
    // heuristic passes; stage 1 then reads into the bytes after the
    // input, which are an ASan redzone for heap strings.
    const simdjson::padded_string input(utf8Json.data(), utf8Json.size());
    return parseDomToOwn(simdjson::padded_string_view(input.data(),
                                                      input.size(),
                                                      input.capacity()),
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
    // See tryParseJsonFastToOwn: materialize so stage 1 never reads
    // past the caller buffer (ASan redzone on heap strings).
    const simdjson::padded_string input(utf8Json.data(), utf8Json.size());
    return parseOnDemandToOwn(simdjson::padded_string_view(input.data(),
                                                           input.size(),
                                                           input.capacity()),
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
