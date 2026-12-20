#include "JsonicBridge.h"

#include <jsonic.h>

#include <drogon/utils/JsonBinding.h>
#include <drogon/utils/JsonSerialize.h>

#include <charconv>
#include <cmath>
#include <cstdint>
#include <optional>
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

std::string simdErrorString(jsonic::error_code error)
{
    std::string message{"jsonic error "};
    message.reserve(48);
    message.append(std::to_string(static_cast<int>(error)));
    message.append(": ");
    const char *text = jsonic::error_message(error);
    message.append(text != nullptr ? text : "unknown");
    return message;
}
// Detects whether the standard library provides std::from_chars for a
// floating-point type. The MSVC STL does not, so calling
// std::from_chars(first, last, doubleValue) there is a compile error; this
// concept lets parseBigIntToken() fall back to a portable parser instead.
template <typename T>
concept CanFromChars = requires(const char *f, const char *l, T &v) {
    { std::from_chars(f, l, v) };
};

// Portable fallback for std::from_chars on floating-point types. BigInt
// tokens are decimal integers (optional leading sign, then digits only), so
// digit accumulation is sufficient; rounding differences versus from_chars
// are irrelevant for the already-lossy bigint->double conversion. Overflow
// saturates to infinity, mirroring the from_chars result_out_of_range path.
[[maybe_unused]] bool parseBigIntTokenPortable(std::string_view token,
                                                double &out) noexcept
{
    const char *p = token.data();
    const char *end = p + token.size();
    bool negative = false;
    if (p < end && (*p == '-' || *p == '+'))
    {
        negative = (*p == '-');
        ++p;
    }
    if (p >= end)
        return false;
    double value = 0.0;
    for (; p < end; ++p)
    {
        const char c = *p;
        if (c < '0' || c > '9')
            return false;
        value = value * 10.0 + static_cast<double>(c - '0');
    }
    if (!std::isfinite(value))
    {
        out = negative ? -std::numeric_limits<double>::infinity()
                       : std::numeric_limits<double>::infinity();
        return true;
    }
    out = negative ? -value : value;
    return true;
}

bool parseBigIntToken(std::string_view token, double &out) noexcept
{
    if (token.empty())
    {
        return false;
    }
    if constexpr (CanFromChars<double>)
    {
        const char *first = token.data();
        const char *last = first + token.size();
        double value = 0.0;
        const auto result = std::from_chars(first, last, value);
        if (result.ec == std::errc::result_out_of_range)
        {
            out = token.front() == '-'
                      ? -std::numeric_limits<double>::infinity()
                      : std::numeric_limits<double>::infinity();
            return true;
        }
        if (result.ec != std::errc{} || result.ptr != last)
        {
            return false;
        }
        out = value;
        return true;
    }
    else
    {
        return parseBigIntTokenPortable(token, out);
    }
}
bool convertElementToOwn(const jsonic::dom::element &element,
                         JsonValue &out,
                         size_t depth,
                         size_t &count,
                         const JsonicParseOptions &options,
                         std::string *errorOut)
{
    if (++count > options.maxElements)
    {
        return failWith(errorOut, "jsonic bridge: element count limit exceeded");
    }
    if (depth > options.maxDepth)
    {
        return failWith(errorOut, "jsonic bridge: depth limit exceeded");
    }

    switch (element.type())
    {
        case jsonic::dom::element_type::NULL_VALUE:
            out = JsonValue();
            return true;

        case jsonic::dom::element_type::BOOL:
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

        case jsonic::dom::element_type::INT64:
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

        case jsonic::dom::element_type::UINT64:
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

        case jsonic::dom::element_type::DOUBLE:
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

        case jsonic::dom::element_type::STRING:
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

        case jsonic::dom::element_type::ARRAY:
        {
            auto result = element.get_array();
            jsonic::dom::array domArray;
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

        case jsonic::dom::element_type::OBJECT:
        {
            auto result = element.get_object();
            jsonic::dom::object domObject;
            const auto error = std::move(result).get(domObject);
            if (error)
            {
                return failWith(errorOut, simdErrorString(error));
            }
            JsonValue object(JsonValue::Type::Object);
            std::vector<JsonValue::Object::value_type> fields;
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
                fields.emplace_back(field.key, std::move(converted));
            }
            object.members().assignSorted(std::move(fields));
            out = std::move(object);
            return true;
        }

        case jsonic::dom::element_type::BIGINT:
        {
            if (!options.bigintAsDouble)
            {
                return failWith(errorOut,
                                "jsonic bridge: integer out of range");
            }
            std::string_view digits;
            const auto error = element.get_bigint().get(digits);
            if (error)
            {
                return failWith(errorOut, simdErrorString(error));
            }
            double value = 0.0;
            if (!parseBigIntToken(digits, value))
            {
                return failWith(errorOut,
                                "jsonic bridge: integer out of range");
            }
            out = JsonValue(value);
            return true;
        }
    }
    return failWith(errorOut, "jsonic bridge: unknown element type");
}
struct ThreadLocalDomParserState
{
    jsonic::dom::parser parser;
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
    const JsonicParseOptions &options;
    ParserTrimGuard(TrimFn fn, const JsonicParseOptions &opts) noexcept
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
constexpr std::size_t kMaxParserDepth = 65536;
std::size_t requiredParserDepth(const JsonicParseOptions &options)
{
    std::size_t depth = options.maxDepth;
    if (depth == 0)
    {
        depth = 1;
    }
    if (depth < 1024)
    {
        return depth;
    }
    return depth < kMaxParserDepth ? depth : kMaxParserDepth;
}
std::size_t geometricCapacity(std::size_t current, std::size_t needed)
{
    if (current >= needed)
    {
        return current;
    }
    std::size_t capacity = 1;
    while (capacity < needed)
    {
        if (capacity > (std::numeric_limits<std::size_t>::max)() / 2)
        {
            return needed;
        }
        capacity <<= 1;
    }
    return capacity;
}
std::size_t resolvedRetainedCeiling(const JsonicParseOptions &options)
{
    return options.maxRetainedBytes == kJsonDefaultMaxRetainedBytes
               ? defaultJsonMaxRetainedBytes()
               : options.maxRetainedBytes;
}
bool ensureDomParserCapacity(size_t viewSize,
                             const JsonicParseOptions &options,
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
        geometricCapacity(state.parser.capacity(), viewSize);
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
void trimDomParser(const JsonicParseOptions &options)
{
    auto &state = threadLocalDomParserState();
    const std::size_t ceiling = resolvedRetainedCeiling(options);
    if (ceiling == 0 || state.parser.capacity() <= ceiling)
    {
        return;
    }
    state.parser = jsonic::dom::parser();
    state.allocatedDepth = 0;
    const std::size_t warmDepth = requiredParserDepth(options);
    if (state.parser.allocate(ceiling, warmDepth) == jsonic::SUCCESS)
    {
        state.allocatedDepth = warmDepth;
    }
}

bool parseOnDemandToOwn(jsonic::padded_string_view view,
                        JsonValue &out,
                        std::string *errorOut,
                        const JsonicParseOptions &options);

bool parseDomToOwn(jsonic::padded_string_view view,
                   JsonValue &out,
                   std::string *errorOut,
                   const JsonicParseOptions &options)
{
    try
    {
        [[maybe_unused]] const ParserTrimGuard trimGuard(trimDomParser,
                                                         options);
        auto &state = threadLocalDomParserState();
        if (!ensureDomParserCapacity(view.size(), options, errorOut))
        {
            return false;
        }
        auto document = state.parser.parse(view);
        jsonic::dom::element root;
        const auto error = std::move(document).get(root);
        if (error)
        {
            if (error == jsonic::BIGINT_ERROR && options.bigintAsDouble)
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
                        std::string{"jsonic bridge: "} + ex.what());
    }
}

struct ThreadLocalOnDemandParserState
{
    jsonic::ondemand::parser parser;
    std::size_t allocatedDepth{0};
};
ThreadLocalOnDemandParserState &threadLocalOnDemandParserState()
{
    thread_local ThreadLocalOnDemandParserState state;
    return state;
}
thread_local bool onDemandReaderActive{false};
bool ensureOnDemandParserCapacity(size_t viewSize,
                                  const JsonicParseOptions &options,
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
        geometricCapacity(state.parser.capacity(), viewSize);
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
void trimOnDemandParser(const JsonicParseOptions &options)
{
    auto &state = threadLocalOnDemandParserState();
    const std::size_t ceiling = resolvedRetainedCeiling(options);
    if (ceiling == 0 || state.parser.capacity() <= ceiling)
    {
        return;
    }
    state.parser = jsonic::ondemand::parser();
    state.allocatedDepth = 0;
    const std::size_t warmDepth = requiredParserDepth(options);
    if (state.parser.allocate(ceiling, warmDepth) == jsonic::SUCCESS)
    {
        state.allocatedDepth = warmDepth;
    }
}
bool convertValueToOwn(jsonic::ondemand::value &value,
                       JsonValue &out,
                       size_t depth,
                       size_t &count,
                       const JsonicParseOptions &options,
                       std::string *errorOut,
                       bool countCurrentNode = true)
{
    if (countCurrentNode && ++count > options.maxElements)
    {
        return failWith(errorOut, "jsonic bridge: element count limit exceeded");
    }
    if (depth > options.maxDepth)
    {
        return failWith(errorOut, "jsonic bridge: depth limit exceeded");
    }

    jsonic::ondemand::json_type type{};
    const auto typeError = value.type().get(type);
    if (typeError)
    {
        return failWith(errorOut, simdErrorString(typeError));
    }

    switch (type)
    {
        case jsonic::ondemand::json_type::null:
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

        case jsonic::ondemand::json_type::boolean:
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

        case jsonic::ondemand::json_type::number:
        {
            const std::string_view rawToken = value.raw_json_token();
            jsonic::ondemand::number number{};
            const auto error = value.get_number().get(number);
            if (error)
            {
                if (error == jsonic::BIGINT_ERROR)
                {
                    if (!options.bigintAsDouble)
                    {
                        return failWith(
                            errorOut,
                            "jsonic bridge: integer out of range");
                    }
                    const std::string_view token = rawToken;
                    if (token.empty())
                    {
                        return failWith(
                            errorOut,
                            "jsonic bridge: integer out of range");
                    }
                    double parsed = 0.0;
                    if (!parseBigIntToken(token, parsed))
                    {
                        return failWith(
                            errorOut,
                            "jsonic bridge: integer out of range");
                    }
                    out = JsonValue(parsed);
                    return true;
                }
                return failWith(errorOut, simdErrorString(error));
            }
            switch (number.get_number_type())
            {
                case jsonic::ondemand::number_type::signed_integer:
                    out = JsonValue(number.get_int64());
                    return true;
                case jsonic::ondemand::number_type::unsigned_integer:
                    out = JsonValue(number.get_uint64());
                    return true;
                case jsonic::ondemand::number_type::floating_point_number:
                    out = JsonValue(number.get_double());
                    return true;
                default:
                    return failWith(errorOut,
                                    "jsonic bridge: integer out of range");
            }
        }

        case jsonic::ondemand::json_type::string:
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

        case jsonic::ondemand::json_type::array:
        {
            auto arrayResult = value.get_array();
            jsonic::ondemand::array odArray;
            const auto arrayError = std::move(arrayResult).get(odArray);
            if (arrayError)
            {
                return failWith(errorOut, simdErrorString(arrayError));
            }
            JsonValue array(JsonValue::Type::Array);
            auto beginResult = odArray.begin();
            jsonic::ondemand::array_iterator it{};
            const auto beginError = std::move(beginResult).get(it);
            if (beginError)
            {
                return failWith(errorOut, simdErrorString(beginError));
            }
            auto endResult = odArray.end();
            jsonic::ondemand::array_iterator endIt{};
            const auto endError = std::move(endResult).get(endIt);
            if (endError)
            {
                return failWith(errorOut, simdErrorString(endError));
            }
            for (; it != endIt; ++it)
            {
                auto elemResult = *it;
                jsonic::ondemand::value elem{};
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

        case jsonic::ondemand::json_type::object:
        {
            auto objectResult = value.get_object();
            jsonic::ondemand::object odObject;
            const auto objectError = std::move(objectResult).get(odObject);
            if (objectError)
            {
                return failWith(errorOut, simdErrorString(objectError));
            }
            JsonValue object(JsonValue::Type::Object);
            std::vector<JsonValue::Object::value_type> fields;
            auto beginResult = odObject.begin();
            jsonic::ondemand::object_iterator it{};
            const auto beginError = std::move(beginResult).get(it);
            if (beginError)
            {
                return failWith(errorOut, simdErrorString(beginError));
            }
            auto endResult = odObject.end();
            jsonic::ondemand::object_iterator endIt{};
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
                jsonic::ondemand::value fieldValue{};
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
                fields.emplace_back(key, std::move(converted));
            }
            object.members().assignSorted(std::move(fields));
            out = std::move(object);
            return true;
        }

        default:
            return failWith(errorOut, "jsonic bridge: unknown element type");
    }
}

bool parseOnDemandToOwn(jsonic::padded_string_view view,
                        JsonValue &out,
                        std::string *errorOut,
                        const JsonicParseOptions &options)
{
    if (onDemandReaderActive)
    {
        return failWith(
            errorOut,
            "jsonic bridge: On-Demand parse while a JsonReader is "
            "open on this thread");
    }
    try
    {
        [[maybe_unused]] const ParserTrimGuard trimGuard(
            trimOnDemandParser, options);
        auto &state = threadLocalOnDemandParserState();
        if (!ensureOnDemandParserCapacity(view.size(), options, errorOut))
        {
            return false;
        }
        auto documentResult = state.parser.iterate(view);
        jsonic::ondemand::document document;
        const auto documentError =
            std::move(documentResult).get(document);
        if (documentError)
        {
            return failWith(errorOut, simdErrorString(documentError));
        }
        auto valueResult = document.get_value();
        jsonic::ondemand::value root{};
        const auto valueError = std::move(valueResult).get(root);
        if (valueError == jsonic::SCALAR_DOCUMENT_AS_VALUE)
        {
            jsonic::ondemand::json_type dtype{};
            const auto typeError = document.type().get(dtype);
            if (typeError)
            {
                return failWith(errorOut, simdErrorString(typeError));
            }
            switch (dtype)
            {
                case jsonic::ondemand::json_type::null:
                    out = JsonValue();
                    return true;
                case jsonic::ondemand::json_type::boolean:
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
                case jsonic::ondemand::json_type::string:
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
                case jsonic::ondemand::json_type::number:
                {
                    std::string_view token;
                    const auto tokenError =
                        document.raw_json_token().get(token);
                    jsonic::ondemand::number number{};
                    const auto err = document.get_number().get(number);
                    if (!err)
                    {
                        switch (number.get_number_type())
                        {
                            case jsonic::ondemand::number_type::
                                signed_integer:
                                out = JsonValue(number.get_int64());
                                return true;
                            case jsonic::ondemand::number_type::
                                unsigned_integer:
                                out = JsonValue(number.get_uint64());
                                return true;
                            case jsonic::ondemand::number_type::
                                floating_point_number:
                                out = JsonValue(number.get_double());
                                return true;
                            default:
                                break;
                        }
                    }
                    if (err == jsonic::BIGINT_ERROR &&
                        options.bigintAsDouble && !tokenError &&
                        !token.empty())
                    {
                        double parsed = 0.0;
                        if (parseBigIntToken(token, parsed))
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
                        std::string{"jsonic bridge: "} + ex.what());
    }
}

}

struct JsonReader::Impl
{
    struct Frame
    {
        bool isArray{true};
        bool fieldLookup{false};
        jsonic::ondemand::value parent{};
        JsonKind parentKind{JsonKind::Unknown};
        std::size_t parentDepth{0};
        bool hasChild{false};
        jsonic::ondemand::array array{};
        jsonic::ondemand::array_iterator iterator{};
        jsonic::ondemand::array_iterator endIterator{};
        jsonic::ondemand::object object{};
        jsonic::ondemand::object_iterator objectIterator{};
        jsonic::ondemand::object_iterator objectEndIterator{};
        std::optional<jsonic::ondemand::object> lookupObject{};
        bool lookupObjectValid{false};
    };
    explicit Impl(jsonic::padded_string in,
                  const JsonicParseOptions &opts)
        : input(std::move(in)), options(opts)
    {
    }
    jsonic::padded_string input;
    jsonic::ondemand::document document{};
    jsonic::ondemand::value current{};
    bool scalarRoot{false};
    JsonKind currentKind{JsonKind::Unknown};
    std::size_t currentDepth{0};
    std::size_t count{0};
    JsonicParseOptions options;
    std::vector<Frame> frames;
    std::string_view currentFieldName{};
    bool failed{false};
    bool closed{false};
    std::string error;
    bool numberCached{false};
    JsonNumberInfo numberCache{};
    std::optional<jsonic::ondemand::object> lookupObject{};
    bool lookupObjectValid{false};
    bool fail(std::string message)
    {
        if (error.empty())
        {
            error = std::move(message);
        }
        failed = true;
        return false;
    }
    bool enterNode(std::size_t depth)
    {
        if (++count > options.maxElements)
        {
            return fail(
                "jsonic bridge: element count limit exceeded");
        }
        if (depth > options.maxDepth)
        {
            return fail("jsonic bridge: depth limit exceeded");
        }
        return true;
    }
    void setCurrent(jsonic::ondemand::value value,
                    JsonKind kind,
                    std::size_t depth,
                    bool preserveLookupObject = false)
    {
        current = value;
        currentKind = kind;
        currentDepth = depth;
        numberCached = false;
        currentFieldName = {};
        if (!preserveLookupObject)
        {
            lookupObjectValid = false;
            lookupObject.reset();
        }
    }
    void closeAndTrim()
    {
        if (closed)
        {
            return;
        }
        closed = true;
        frames.clear();
        lookupObjectValid = false;
        lookupObject.reset();
        current = jsonic::ondemand::value{};
        currentFieldName = {};
        document = jsonic::ondemand::document{};
        trimOnDemandParser(options);
        onDemandReaderActive = false;
    }
};

JsonKind jsonKindOf(jsonic::ondemand::json_type type) noexcept
{
    switch (type)
    {
        case jsonic::ondemand::json_type::null:
            return JsonKind::Null;
        case jsonic::ondemand::json_type::boolean:
            return JsonKind::Bool;
        case jsonic::ondemand::json_type::number:
            return JsonKind::Number;
        case jsonic::ondemand::json_type::string:
            return JsonKind::String;
        case jsonic::ondemand::json_type::array:
            return JsonKind::Array;
        case jsonic::ondemand::json_type::object:
            return JsonKind::Object;
        default:
            return JsonKind::Unknown;
    }
}

bool jsonValueKind(JsonReader::Impl &impl,
                   jsonic::ondemand::value &value,
                   JsonKind &out)
{
    jsonic::ondemand::json_type type{};
    const auto error = value.type().get(type);
    if (error)
    {
        return impl.fail(simdErrorString(error));
    }
    out = jsonKindOf(type);
    return true;
}

bool fillBigIntNumber(JsonReader::Impl &impl,
                      std::string_view token,
                      bool haveToken,
                      JsonNumberInfo &info)
{
    if (!impl.options.bigintAsDouble || !haveToken || token.empty())
    {
        return impl.fail("jsonic bridge: integer out of range");
    }
    double parsed = 0.0;
    if (!parseBigIntToken(token, parsed))
    {
        return impl.fail("jsonic bridge: integer out of range");
    }
    info.kind = JsonNumberKind::BigInt;
    info.doubleValue = parsed;
    return true;
}

bool fillNumberCache(JsonReader::Impl &impl)
{
    if (impl.numberCached)
    {
        return true;
    }
    JsonNumberInfo info;
    if (impl.scalarRoot)
    {
        std::string_view token;
        const auto tokenError = impl.document.raw_json_token().get(token);
        jsonic::ondemand::number number{};
        const auto error = impl.document.get_number().get(number);
        if (!error)
        {
            switch (number.get_number_type())
            {
                case jsonic::ondemand::number_type::signed_integer:
                    info.kind = JsonNumberKind::SignedInteger;
                    info.signedValue = number.get_int64();
                    info.unsignedValue =
                        static_cast<uint64_t>(info.signedValue);
                    info.doubleValue =
                        static_cast<double>(info.signedValue);
                    break;
                case jsonic::ondemand::number_type::unsigned_integer:
                    info.kind = JsonNumberKind::UnsignedInteger;
                    info.unsignedValue = number.get_uint64();
                    info.signedValue =
                        static_cast<int64_t>(info.unsignedValue);
                    info.doubleValue =
                        static_cast<double>(info.unsignedValue);
                    break;
                case jsonic::ondemand::number_type::floating_point_number:
                    info.kind = JsonNumberKind::FloatingPoint;
                    info.doubleValue = number.get_double();
                    break;
                default:
                    return impl.fail(
                        "jsonic bridge: integer out of range");
            }
            impl.numberCache = info;
            impl.numberCached = true;
            return true;
        }
        if (error == jsonic::BIGINT_ERROR &&
            fillBigIntNumber(impl, token, !tokenError, info))
        {
            impl.numberCache = info;
            impl.numberCached = true;
            return true;
        }
        if (impl.failed)
        {
            return false;
        }
        return impl.fail(simdErrorString(error ? error : tokenError));
    }
    const std::string_view rawToken = impl.current.raw_json_token();
    jsonic::ondemand::number number{};
    const auto error = impl.current.get_number().get(number);
    if (!error)
    {
        switch (number.get_number_type())
        {
            case jsonic::ondemand::number_type::signed_integer:
                info.kind = JsonNumberKind::SignedInteger;
                info.signedValue = number.get_int64();
                info.unsignedValue =
                    static_cast<uint64_t>(info.signedValue);
                info.doubleValue = static_cast<double>(info.signedValue);
                break;
            case jsonic::ondemand::number_type::unsigned_integer:
                info.kind = JsonNumberKind::UnsignedInteger;
                info.unsignedValue = number.get_uint64();
                info.signedValue =
                    static_cast<int64_t>(info.unsignedValue);
                info.doubleValue =
                    static_cast<double>(info.unsignedValue);
                break;
            case jsonic::ondemand::number_type::floating_point_number:
                info.kind = JsonNumberKind::FloatingPoint;
                info.doubleValue = number.get_double();
                break;
            default:
                return impl.fail("jsonic bridge: integer out of range");
        }
        impl.numberCache = info;
        impl.numberCached = true;
        return true;
    }
    if (error == jsonic::BIGINT_ERROR &&
        fillBigIntNumber(impl, rawToken, true, info))
    {
        impl.numberCache = info;
        impl.numberCached = true;
        return true;
    }
    if (impl.failed)
    {
        return false;
    }
    return impl.fail(simdErrorString(error));
}

JsonReader::JsonReader() noexcept = default;

JsonReader::~JsonReader()
{
    if (impl_ != nullptr)
    {
        impl_->closeAndTrim();
        impl_.reset();
    }
}

JsonReader::JsonReader(JsonReader &&other) noexcept
    : impl_(std::move(other.impl_))
{
}

JsonReader &JsonReader::operator=(JsonReader &&other) noexcept
{
    if (this != &other)
    {
        if (impl_ != nullptr)
        {
            impl_->closeAndTrim();
            impl_.reset();
        }
        impl_ = std::move(other.impl_);
    }
    return *this;
}

bool JsonReader::failed() const noexcept
{
    return impl_ != nullptr && impl_->failed;
}

const std::string &JsonReader::error() const
{
    if (impl_ == nullptr)
    {
        static const std::string empty;
        return empty;
    }
    return impl_->error;
}

bool JsonReader::failWith(std::string message)
{
    if (impl_ == nullptr)
    {
        return false;
    }
    return impl_->fail(std::move(message));
}

JsonKind JsonReader::kind() const noexcept
{
    return impl_ != nullptr ? impl_->currentKind : JsonKind::Unknown;
}

bool JsonReader::numberInfo(JsonNumberInfo &out)
{
    if (impl_ == nullptr)
    {
        return false;
    }
    if (!isNumber())
    {
        return failJsonTypeMismatch(*this, "number");
    }
    if (!fillNumberCache(*impl_))
    {
        return false;
    }
    out = impl_->numberCache;
    return true;
}

bool JsonReader::asBool(bool &out)
{
    if (impl_ == nullptr)
    {
        return false;
    }
    if (!isBool())
    {
        return failJsonTypeMismatch(*this, "bool");
    }
    const auto error = impl_->scalarRoot
                           ? impl_->document.get_bool().get(out)
                           : impl_->current.get_bool().get(out);
    if (error)
    {
        return impl_->fail(simdErrorString(error));
    }
    return true;
}

bool JsonReader::asInt64(int64_t &out)
{
    JsonNumberInfo info;
    if (!numberInfo(info))
    {
        return false;
    }
    switch (info.kind)
    {
        case JsonNumberKind::SignedInteger:
            out = info.signedValue;
            return true;
        case JsonNumberKind::UnsignedInteger:
            if (info.unsignedValue >
                static_cast<uint64_t>(
                    (std::numeric_limits<int64_t>::max)()))
            {
                return failJsonOutOfRange(*this);
            }
            out = static_cast<int64_t>(info.unsignedValue);
            return true;
        case JsonNumberKind::BigInt:
            return failJsonOutOfRange(*this);
        case JsonNumberKind::FloatingPoint:
            return failJsonTypeMismatch(*this, "integer");
    }
    return failJsonTypeMismatch(*this, "integer");
}

bool JsonReader::asUint64(uint64_t &out)
{
    JsonNumberInfo info;
    if (!numberInfo(info))
    {
        return false;
    }
    switch (info.kind)
    {
        case JsonNumberKind::UnsignedInteger:
            out = info.unsignedValue;
            return true;
        case JsonNumberKind::SignedInteger:
            if (info.signedValue < 0)
            {
                return failJsonOutOfRange(*this);
            }
            out = static_cast<uint64_t>(info.signedValue);
            return true;
        case JsonNumberKind::BigInt:
            return failJsonOutOfRange(*this);
        case JsonNumberKind::FloatingPoint:
            return failJsonTypeMismatch(*this, "integer");
    }
    return failJsonTypeMismatch(*this, "integer");
}

bool JsonReader::asDouble(double &out)
{
    JsonNumberInfo info;
    if (!numberInfo(info))
    {
        return false;
    }
    out = info.doubleValue;
    return true;
}

bool JsonReader::asString(std::string_view &out)
{
    if (impl_ == nullptr)
    {
        return false;
    }
    if (!isString())
    {
        return failJsonTypeMismatch(*this, "string");
    }
    const auto error = impl_->scalarRoot
                           ? impl_->document.get_string().get(out)
                           : impl_->current.get_string().get(out);
    if (error)
    {
        return impl_->fail(simdErrorString(error));
    }
    return true;
}

bool JsonReader::asJsonValue(JsonValue &out)
{
    if (impl_ == nullptr)
    {
        return false;
    }
    JsonValue converted;
    if (impl_->scalarRoot)
    {
        switch (impl_->currentKind)
        {
            case JsonKind::Null:
                out = JsonValue();
                return true;
            case JsonKind::Bool:
            {
                bool flag = false;
                const auto err = impl_->document.get_bool().get(flag);
                if (err)
                {
                    return impl_->fail(simdErrorString(err));
                }
                out = JsonValue(flag);
                return true;
            }
            case JsonKind::String:
            {
                std::string_view text;
                const auto err = impl_->document.get_string().get(text);
                if (err)
                {
                    return impl_->fail(simdErrorString(err));
                }
                out = JsonValue(text);
                return true;
            }
            case JsonKind::Number:
            {
                JsonNumberInfo info;
                if (!numberInfo(info))
                {
                    return false;
                }
                switch (info.kind)
                {
                    case JsonNumberKind::SignedInteger:
                        out = JsonValue(info.signedValue);
                        return true;
                    case JsonNumberKind::UnsignedInteger:
                        out = JsonValue(info.unsignedValue);
                        return true;
                    case JsonNumberKind::FloatingPoint:
                    case JsonNumberKind::BigInt:
                        out = JsonValue(info.doubleValue);
                        return true;
                }
                return impl_->fail(
                    "jsonic bridge: integer out of range");
            }
            default:
                return impl_->fail(
                    "jsonic bridge: unknown element type");
        }
    }
    if (!convertValueToOwn(impl_->current,
                           converted,
                           impl_->currentDepth,
                           impl_->count,
                           impl_->options,
                           &impl_->error,
                           false))
    {
        impl_->failed = true;
        return false;
    }
    out = std::move(converted);
    return true;
}

bool JsonReader::enterArray()
{
    if (impl_ == nullptr)
    {
        return false;
    }
    if (!isArray())
    {
        return failJsonTypeMismatch(*this, "array");
    }
    Impl::Frame frame;
    frame.isArray = true;
    frame.parent = impl_->current;
    frame.parentKind = impl_->currentKind;
    frame.parentDepth = impl_->currentDepth;
    jsonic::ondemand::array array{};
    const auto arrayError =
        std::move(impl_->current.get_array()).get(array);
    if (arrayError)
    {
        return impl_->fail(simdErrorString(arrayError));
    }
    frame.array = array;
    const auto beginError =
        std::move(array.begin()).get(frame.iterator);
    if (beginError)
    {
        return impl_->fail(simdErrorString(beginError));
    }
    const auto endError = std::move(array.end()).get(frame.endIterator);
    if (endError)
    {
        return impl_->fail(simdErrorString(endError));
    }
    impl_->frames.push_back(std::move(frame));
    impl_->current = jsonic::ondemand::value{};
    impl_->currentKind = JsonKind::Unknown;
    impl_->currentFieldName = {};
    impl_->numberCached = false;
    return true;
}

bool JsonReader::nextArrayElement()
{
    if (impl_ == nullptr)
    {
        return false;
    }
    if (impl_->frames.empty() || !impl_->frames.back().isArray ||
        impl_->frames.back().fieldLookup)
    {
        return impl_->fail(
            "json binding: nextArrayElement outside array");
    }
    Impl::Frame &frame = impl_->frames.back();
    if (frame.hasChild)
    {
        ++frame.iterator;
        frame.hasChild = false;
    }
    if (frame.iterator == frame.endIterator)
    {
        impl_->currentKind = JsonKind::Unknown;
        return false;
    }
    auto elemResult = *frame.iterator;
    jsonic::ondemand::value elem{};
    const auto elemError = std::move(elemResult).get(elem);
    if (elemError)
    {
        return impl_->fail(simdErrorString(elemError));
    }
    JsonKind kind{JsonKind::Unknown};
    if (!jsonValueKind(*impl_, elem, kind))
    {
        return false;
    }
    const std::size_t childDepth = frame.parentDepth + 1;
    if (!impl_->enterNode(childDepth))
    {
        return false;
    }
    frame.hasChild = true;
    impl_->setCurrent(elem, kind, childDepth);
    return true;
}

bool JsonReader::enterObject()
{
    if (impl_ == nullptr)
    {
        return false;
    }
    if (!isObject())
    {
        return failJsonTypeMismatch(*this, "object");
    }
    Impl::Frame frame;
    frame.isArray = false;
    frame.parent = impl_->current;
    frame.parentKind = impl_->currentKind;
    frame.parentDepth = impl_->currentDepth;
    jsonic::ondemand::object object{};
    const auto objectError =
        std::move(impl_->current.get_object()).get(object);
    if (objectError)
    {
        return impl_->fail(simdErrorString(objectError));
    }
    frame.object = object;
    const auto beginError =
        std::move(object.begin()).get(frame.objectIterator);
    if (beginError)
    {
        return impl_->fail(simdErrorString(beginError));
    }
    const auto endError =
        std::move(object.end()).get(frame.objectEndIterator);
    if (endError)
    {
        return impl_->fail(simdErrorString(endError));
    }
    impl_->frames.push_back(std::move(frame));
    impl_->current = jsonic::ondemand::value{};
    impl_->currentKind = JsonKind::Unknown;
    impl_->currentFieldName = {};
    impl_->numberCached = false;
    return true;
}

bool JsonReader::nextObjectField()
{
    if (impl_ == nullptr)
    {
        return false;
    }
    if (impl_->frames.empty() || impl_->frames.back().isArray ||
        impl_->frames.back().fieldLookup)
    {
        return impl_->fail(
            "json binding: nextObjectField outside object");
    }
    Impl::Frame &frame = impl_->frames.back();
    if (frame.hasChild)
    {
        ++frame.objectIterator;
        frame.hasChild = false;
    }
    if (frame.objectIterator == frame.objectEndIterator)
    {
        impl_->currentKind = JsonKind::Unknown;
        impl_->currentFieldName = {};
        return false;
    }
    auto fieldResult = *frame.objectIterator;
    std::string_view key;
    const auto keyError = fieldResult.unescaped_key().get(key);
    if (keyError)
    {
        return impl_->fail(simdErrorString(keyError));
    }
    jsonic::ondemand::value fieldValue{};
    const auto valueError = fieldResult.value().get(fieldValue);
    if (valueError)
    {
        return impl_->fail(simdErrorString(valueError));
    }
    JsonKind kind{JsonKind::Unknown};
    if (!jsonValueKind(*impl_, fieldValue, kind))
    {
        return false;
    }
    const std::size_t childDepth = frame.parentDepth + 1;
    if (!impl_->enterNode(childDepth))
    {
        return false;
    }
    frame.hasChild = true;
    impl_->setCurrent(fieldValue, kind, childDepth);
    impl_->currentFieldName = key;
    return true;
}

bool JsonReader::leaveArray()
{
    if (impl_ == nullptr)
    {
        return false;
    }
    if (impl_->frames.empty() || !impl_->frames.back().isArray ||
        impl_->frames.back().fieldLookup)
    {
        return impl_->fail("json binding: leaveArray outside array");
    }
    Impl::Frame frame = std::move(impl_->frames.back());
    impl_->frames.pop_back();
    impl_->setCurrent(frame.parent, frame.parentKind, frame.parentDepth);
    return true;
}

bool JsonReader::leaveObject()
{
    if (impl_ == nullptr)
    {
        return false;
    }
    if (impl_->frames.empty() || impl_->frames.back().isArray ||
        impl_->frames.back().fieldLookup)
    {
        return impl_->fail("json binding: leaveObject outside object");
    }
    Impl::Frame frame = std::move(impl_->frames.back());
    impl_->frames.pop_back();
    impl_->setCurrent(frame.parent, frame.parentKind, frame.parentDepth);
    return true;
}

std::string_view JsonReader::fieldName() const
{
    return impl_ != nullptr ? impl_->currentFieldName
                            : std::string_view{};
}

bool JsonReader::findField(std::string_view name)
{
    if (impl_ == nullptr)
    {
        return false;
    }
    if (!isObject())
    {
        return failJsonTypeMismatch(*this, "object");
    }
    if (!impl_->lookupObjectValid)
    {
        jsonic::ondemand::object object{};
        const auto objectError =
            std::move(impl_->current.get_object()).get(object);
        if (objectError)
        {
            return impl_->fail(simdErrorString(objectError));
        }
        impl_->lookupObject = object;
        impl_->lookupObjectValid = true;
    }
    bool resetOk = false;
    const auto resetError = impl_->lookupObject->reset().get(resetOk);
    if (resetError)
    {
        return impl_->fail(simdErrorString(resetError));
    }
    jsonic::ondemand::value fieldValue{};
    const auto findError =
        impl_->lookupObject->find_field_unordered(name).get(fieldValue);
    if (findError == jsonic::NO_SUCH_FIELD)
    {
        return false;
    }
    if (findError)
    {
        return impl_->fail(simdErrorString(findError));
    }
    JsonKind kind{JsonKind::Unknown};
    if (!jsonValueKind(*impl_, fieldValue, kind))
    {
        return false;
    }
    const std::size_t childDepth = impl_->currentDepth + 1;
    if (!impl_->enterNode(childDepth))
    {
        return false;
    }
    Impl::Frame frame;
    frame.isArray = false;
    frame.fieldLookup = true;
    frame.parent = impl_->current;
    frame.parentKind = impl_->currentKind;
    frame.parentDepth = impl_->currentDepth;
    frame.lookupObject = impl_->lookupObject;
    frame.lookupObjectValid = impl_->lookupObjectValid;
    impl_->frames.push_back(std::move(frame));
    impl_->setCurrent(fieldValue, kind, childDepth);
    impl_->currentFieldName = name;
    return true;
}

bool JsonReader::leaveField()
{
    if (impl_ == nullptr)
    {
        return false;
    }
    if (impl_->frames.empty() || !impl_->frames.back().fieldLookup)
    {
        return impl_->fail("json binding: leaveField outside field");
    }
    Impl::Frame frame = std::move(impl_->frames.back());
    impl_->frames.pop_back();
    impl_->setCurrent(frame.parent,
                      frame.parentKind,
                      frame.parentDepth,
                      true);
    impl_->lookupObject = std::move(frame.lookupObject);
    impl_->lookupObjectValid = frame.lookupObjectValid;
    return true;
}

bool JsonReader::finish()
{
    if (impl_ == nullptr || impl_->failed)
    {
        return false;
    }
    if (impl_->scalarRoot)
    {
        return true;
    }
    const auto error = impl_->document.validate();
    if (error)
    {
        return impl_->fail(simdErrorString(error));
    }
    return true;
}

bool openJsonReader(std::string_view utf8Json,
                    const JsonValueParseOptions &options,
                    JsonReader &reader,
                    std::string *errorOut)
{
    if (errorOut != nullptr)
    {
        errorOut->clear();
    }
    if (reader.isOpen())
    {
        return failWith(errorOut, "jsonic bridge: reader already open");
    }
    if (utf8Json.empty())
    {
        return failWith(errorOut, "jsonic bridge: empty JSON input");
    }
    const auto bridgeOptions = toBridgeParseOptions(options);
    if (utf8Json.size() > bridgeOptions.maxBytes)
    {
        return failWith(errorOut,
                        "jsonic bridge: input size limit exceeded");
    }
    if (onDemandReaderActive)
    {
        return failWith(errorOut,
                        "jsonic bridge: nested JsonReader is not "
                        "supported");
    }
    auto impl = std::make_unique<JsonReader::Impl>(
        jsonic::padded_string(utf8Json.data(), utf8Json.size()),
        bridgeOptions);
    onDemandReaderActive = true;
    // RAII: if this function exits abnormally (an exception) before the
    // reader takes ownership, clear the thread-local flag so the thread is
    // not permanently poisoned ("nested JsonReader is not supported"). On
    // the success path the guard is disarmed below and the JsonReader
    // clears the flag on close; the failOpen paths clear it via
    // closeAndTrim() (the guard then observes it already false), and the
    // guard also covers an exception thrown inside closeAndTrim().
    struct OnDemandFlagGuard
    {
        bool *flag;
        ~OnDemandFlagGuard()
        {
            if (flag != nullptr && *flag)
                *flag = false;
        }
    } flagGuard{&onDemandReaderActive};
    const auto failOpen = [&]() {
        impl->closeAndTrim();
        return false;
    };
    if (!ensureOnDemandParserCapacity(impl->input.size(), bridgeOptions,
                                      errorOut))
    {
        return failOpen();
    }
    auto &state = threadLocalOnDemandParserState();
    auto documentResult = state.parser.iterate(
        static_cast<jsonic::padded_string_view>(impl->input));
    jsonic::ondemand::document document;
    const auto documentError =
        std::move(documentResult).get(document);
    if (documentError)
    {
        failWith(errorOut, simdErrorString(documentError));
        return failOpen();
    }
    impl->document = std::move(document);
    if (!impl->enterNode(0))
    {
        if (errorOut != nullptr && errorOut->empty())
        {
            *errorOut = impl->error;
        }
        return failOpen();
    }
    auto valueResult = impl->document.get_value();
    jsonic::ondemand::value root{};
    const auto valueError = std::move(valueResult).get(root);
    if (valueError == jsonic::SCALAR_DOCUMENT_AS_VALUE)
    {
        impl->scalarRoot = true;
        jsonic::ondemand::json_type dtype{};
        const auto typeError = impl->document.type().get(dtype);
        if (typeError)
        {
            if (errorOut != nullptr && errorOut->empty())
            {
                *errorOut = simdErrorString(typeError);
            }
            return failOpen();
        }
        impl->currentKind = jsonKindOf(dtype);
    }
    else if (valueError)
    {
        if (errorOut != nullptr && errorOut->empty())
        {
            *errorOut = simdErrorString(valueError);
        }
        return failOpen();
    }
    else
    {
        JsonKind kind{JsonKind::Unknown};
        if (!jsonValueKind(*impl, root, kind))
        {
            if (errorOut != nullptr && errorOut->empty())
            {
                *errorOut = impl->error;
            }
            return failOpen();
        }
        impl->setCurrent(root, kind, 0);
    }
    reader.impl_ = std::move(impl);
    // Success: the reader now owns the flag (cleared on close/disarm).
    flagGuard.flag = nullptr;
    return true;
}

bool tryParseJsonFastPadded(const char *data,
                            size_t len,
                            JsonValue &out,
                            std::string *errorOut,
                            const JsonicParseOptions &options)
{
    if (errorOut != nullptr)
    {
        errorOut->clear();
    }
    if (data == nullptr || len == 0)
    {
        return failWith(errorOut, "jsonic bridge: empty JSON input");
    }
    return tryParseJsonFastToOwn(std::string_view(data, len),
                                 out,
                                 errorOut,
                                 options);
}

bool tryParseJsonFast(std::string_view utf8Json,
                      JsonValue &out,
                      std::string *errorOut,
                      const JsonicParseOptions &options)
{
    return tryParseJsonFastToOwn(utf8Json, out, errorOut, options);
}

JsonValue parseJsonFast(std::string_view utf8Json,
                          std::string *errorOut,
                          const JsonicParseOptions &options)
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

JsonicParseOptions toBridgeParseOptions(
    const JsonValueParseOptions &options)
{
    JsonicParseOptions bridgeOptions;
    bridgeOptions.maxDepth = options.maxDepth;
    bridgeOptions.maxElements = options.maxElements;
    bridgeOptions.maxBytes = options.maxBytes;
    bridgeOptions.bigintAsDouble = options.bigintAsDouble;
    bridgeOptions.maxRetainedBytes =
        options.maxRetainedBytes == kJsonDefaultMaxRetainedBytes
            ? defaultJsonMaxRetainedBytes()
            : options.maxRetainedBytes;
    return bridgeOptions;
}

std::size_t jsonicDomParserRetainedCapacity() noexcept
{
    return threadLocalDomParserState().parser.capacity();
}

std::size_t jsonicOnDemandParserRetainedCapacity() noexcept
{
    return threadLocalOnDemandParserState().parser.capacity();
}

bool tryParseJsonFastToOwn(std::string_view utf8Json,
                           JsonValue &out,
                           std::string *errorOut,
                           const JsonicParseOptions &options)
{
    if (errorOut != nullptr)
    {
        errorOut->clear();
    }
    if (utf8Json.empty())
    {
        return failWith(errorOut, "jsonic bridge: empty JSON input");
    }
    if (utf8Json.size() > options.maxBytes)
    {
        return failWith(errorOut, "jsonic bridge: input size limit exceeded");
    }
    const jsonic::padded_string input(utf8Json.data(), utf8Json.size());
    return parseDomToOwn(static_cast<jsonic::padded_string_view>(input),
                         out,
                         errorOut,
                         options);
}

JsonValue parseJsonFastToOwn(std::string_view utf8Json,
                             std::string *errorOut,
                             const JsonicParseOptions &options)
{
    JsonValue result;
    (void)tryParseJsonFastToOwn(utf8Json, result, errorOut, options);
    return result;
}

bool tryParseJsonFastOnDemand(std::string_view utf8Json,
                              JsonValue &out,
                              std::string *errorOut,
                              const JsonicParseOptions &options)
{
    if (errorOut != nullptr)
    {
        errorOut->clear();
    }
    if (utf8Json.empty())
    {
        return failWith(errorOut, "jsonic bridge: empty JSON input");
    }
    if (utf8Json.size() > options.maxBytes)
    {
        return failWith(errorOut, "jsonic bridge: input size limit exceeded");
    }
    const jsonic::padded_string input(utf8Json.data(), utf8Json.size());
    return parseOnDemandToOwn(
        static_cast<jsonic::padded_string_view>(input),
        out,
        errorOut,
        options);
}

unsigned jsonicBridgeVersion() noexcept
{
    return static_cast<unsigned>(jsonic::JSONIC_VERSION_MAJOR) * 10000u +
           static_cast<unsigned>(jsonic::JSONIC_VERSION_MINOR) * 100u +
           static_cast<unsigned>(jsonic::JSONIC_VERSION_REVISION);
}

}
