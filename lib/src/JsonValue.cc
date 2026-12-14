#include <drogon/JsonValue.h>

#include "SimdJsonBridge.h"

#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <utility>

namespace drogon
{
namespace
{

[[noreturn]] void throwTypeError(const char *fn, const char *expected)
{
    std::string message;
    message.reserve(24 + std::strlen(fn) + std::strlen(expected));
    message.append("JsonValue::");
    message.append(fn);
    message.append("(): requires ");
    message.append(expected);
    throw std::runtime_error(std::move(message));
}

bool isNumericType(JsonValue::Type type) noexcept
{
    return type == JsonValue::Type::Int || type == JsonValue::Type::UInt ||
           type == JsonValue::Type::Double;
}
int compareIntegers(const JsonValue &lhs, const JsonValue &rhs)
{
    const bool lhsIsInt = lhs.type() == JsonValue::Type::Int;
    const bool rhsIsInt = rhs.type() == JsonValue::Type::Int;
    if (lhsIsInt && rhsIsInt)
    {
        const int64_t a = lhs.asInt64();
        const int64_t b = rhs.asInt64();
        return (a > b) - (a < b);
    }
    if (!lhsIsInt && !rhsIsInt)
    {
        const uint64_t a = lhs.asUInt64();
        const uint64_t b = rhs.asUInt64();
        return (a > b) - (a < b);
    }
    if (lhsIsInt)
    {
        const int64_t a = lhs.asInt64();
        if (a < 0)
        {
            return -1;
        }
        const uint64_t ua = static_cast<uint64_t>(a);
        const uint64_t ub = rhs.asUInt64();
        return (ua > ub) - (ua < ub);
    }
    const int64_t b = rhs.asInt64();
    if (b < 0)
    {
        return 1;
    }
    const uint64_t ua = lhs.asUInt64();
    const uint64_t ub = static_cast<uint64_t>(b);
    return (ua > ub) - (ua < ub);
}

long double toLongDouble(const JsonValue &value)
{
    switch (value.type())
    {
        case JsonValue::Type::Int:
            return static_cast<long double>(value.asInt64());
        case JsonValue::Type::UInt:
            return static_cast<long double>(value.asUInt64());
        case JsonValue::Type::Double:
            return static_cast<long double>(value.asDouble());
        default:
            return 0.0L;
    }
}

int compareNumerics(const JsonValue &lhs, const JsonValue &rhs)
{
    const bool eitherDouble = lhs.type() == JsonValue::Type::Double ||
                              rhs.type() == JsonValue::Type::Double;
    if (!eitherDouble)
    {
        return compareIntegers(lhs, rhs);
    }
    const long double a = toLongDouble(lhs);
    const long double b = toLongDouble(rhs);
    const bool aNan = std::isnan(a);
    const bool bNan = std::isnan(b);
    if (aNan || bNan)
    {
        if (aNan && bNan)
        {
            return 0;
        }
        return aNan ? 1 : -1;
    }
    return (a > b) - (a < b);
}

void appendInt64(std::string &out, int64_t value)
{
    char buffer[32];
    const auto result =
        std::to_chars(buffer, buffer + sizeof(buffer), value);
    out.append(buffer, result.ptr);
}

void appendUInt64(std::string &out, uint64_t value)
{
    char buffer[32];
    const auto result =
        std::to_chars(buffer, buffer + sizeof(buffer), value);
    out.append(buffer, result.ptr);
}
bool jsonValuesEqual(const JsonValue &lhs, const JsonValue &rhs)
{
    if (isNumericType(lhs.type()) && isNumericType(rhs.type()))
    {
        return compareNumerics(lhs, rhs) == 0;
    }
    if (lhs.type() != rhs.type())
    {
        return false;
    }
    switch (lhs.type())
    {
        case JsonValue::Type::Null:
            return true;
        case JsonValue::Type::Bool:
            return lhs.asBool() == rhs.asBool();
        case JsonValue::Type::String:
            return lhs.asStringView() == rhs.asStringView();
        case JsonValue::Type::Array:
        {
            const JsonValue::Array &a = lhs.elements();
            const JsonValue::Array &b = rhs.elements();
            if (a.size() != b.size())
            {
                return false;
            }
            for (std::size_t i = 0; i < a.size(); ++i)
            {
                if (!jsonValuesEqual(a[i], b[i]))
                {
                    return false;
                }
            }
            return true;
        }
        case JsonValue::Type::Object:
        {
            const JsonValue::Object &a = lhs.members();
            const JsonValue::Object &b = rhs.members();
            if (a.size() != b.size())
            {
                return false;
            }
            auto ia = a.begin();
            auto ib = b.begin();
            for (; ia != a.end(); ++ia, ++ib)
            {
                if (ia->first != ib->first ||
                    !jsonValuesEqual(ia->second, ib->second))
                {
                    return false;
                }
            }
            return true;
        }
        default:
            return false;
    }
}
}

void JsonValue::appendJsonTo(std::string &out,
                             const JsonValueWriteOptions &options,
                             std::size_t depth) const
{
    if (depth > 10000)
    {
        throw std::runtime_error("JsonValue writer: nesting too deep");
    }
    switch (type())
    {
        case JsonValue::Type::Null:
            out.append("null", 4);
            return;
        case JsonValue::Type::Bool:
            out.append(std::get<bool>(storage_) ? "true" : "false");
            return;
        case JsonValue::Type::Int:
            appendInt64(out, std::get<int64_t>(storage_));
            return;
        case JsonValue::Type::UInt:
            appendUInt64(out, std::get<uint64_t>(storage_));
            return;
        case JsonValue::Type::Double:
            drogon::detail::appendJsonDouble(
                out,
                std::get<double>(storage_),
                options.precision,
                options.precisionType ==
                    JsonValueWriteOptions::FloatPrecisionType::DecimalPlaces);
            return;
        case JsonValue::Type::String:
        {
            const std::string &text = std::get<std::string>(storage_);
            drogon::detail::appendJsonQuotedString(out,
                                                  text.data(),
                                                  text.size(),
                                                  options.emitUTF8);
            return;
        }
        case JsonValue::Type::Array:
        {
            const JsonValue::Array &elements = std::get<Array>(storage_);
            out.push_back('[');
            const bool pretty =
                options.pretty && !elements.empty();
            bool first = true;
            for (const JsonValue &element : elements)
            {
                if (!first)
                {
                    out.push_back(',');
                }
                first = false;
                if (pretty)
                {
                    out.push_back('\n');
                    out.append(options.indentSpaces * (depth + 1), ' ');
                }
                element.appendJsonTo(out, options, depth + 1);
            }
            if (pretty)
            {
                out.push_back('\n');
                out.append(options.indentSpaces * depth, ' ');
            }
            out.push_back(']');
            return;
        }
        case JsonValue::Type::Object:
        {
            const JsonValue::Object &members = std::get<Object>(storage_);
            out.push_back('{');
            const bool pretty =
                options.pretty && !members.empty();
            bool first = true;
            for (const auto &[key, member] : members)
            {
                if (!first)
                {
                    out.push_back(',');
                }
                first = false;
                if (pretty)
                {
                    out.push_back('\n');
                    out.append(options.indentSpaces * (depth + 1), ' ');
                }
                drogon::detail::appendJsonQuotedString(
                    out, key.data(), key.size(), options.emitUTF8);
                out.push_back(':');
                if (pretty)
                {
                    out.push_back(' ');
                }
                member.appendJsonTo(out, options, depth + 1);
            }
            if (pretty)
            {
                out.push_back('\n');
                out.append(options.indentSpaces * depth, ' ');
            }
            out.push_back('}');
            return;
        }
    }
}

std::size_t JsonValue::estimatedJsonSize(
    const JsonValueWriteOptions &options,
    std::size_t depth) const
{
    constexpr std::size_t kEstimateLimit = 16 * 1024 * 1024;
    if (depth > 10000)
    {
        return kEstimateLimit;
    }
    const auto addSaturated = [kEstimateLimit](std::size_t total,
                                               std::size_t part) {
        const std::size_t room = kEstimateLimit - total;
        return part > room ? kEstimateLimit : total + part;
    };
    switch (type())
    {
        case Type::Null:
            return 4;
        case Type::Bool:
            return std::get<bool>(storage_) ? 4 : 5;
        case Type::Int:
        {
            char buffer[32];
            const auto result =
                std::to_chars(buffer, buffer + sizeof(buffer),
                              std::get<int64_t>(storage_));
            return static_cast<std::size_t>(result.ptr - buffer);
        }
        case Type::UInt:
        {
            char buffer[32];
            const auto result =
                std::to_chars(buffer, buffer + sizeof(buffer),
                              std::get<uint64_t>(storage_));
            return static_cast<std::size_t>(result.ptr - buffer);
        }
        case Type::Double:
        {
            if (options.precisionType ==
                JsonValueWriteOptions::FloatPrecisionType::DecimalPlaces)
            {
                return options.precision > 1000
                           ? 1024
                           : static_cast<std::size_t>(options.precision) + 24;
            }
            const std::size_t allowance =
                static_cast<std::size_t>(options.precision) + 8;
            return allowance < 24 ? allowance : 24;
        }
        case Type::String:
            return addSaturated(2, std::get<std::string>(storage_).size());
        case Type::Array:
        {
            const Array &elements = std::get<Array>(storage_);
            std::size_t total = 2;
            const std::size_t childIndent =
                static_cast<std::size_t>(options.indentSpaces) * (depth + 1);
            bool first = true;
            for (const JsonValue &element : elements)
            {
                if (!first)
                {
                    total = addSaturated(total, 1);
                }
                first = false;
                if (options.pretty)
                {
                    total = addSaturated(total, 1);
                    total = addSaturated(total, childIndent);
                }
                total = addSaturated(
                    total, element.estimatedJsonSize(options, depth + 1));
            }
            if (options.pretty && !elements.empty())
            {
                total = addSaturated(total, 1);
                total = addSaturated(
                    total,
                    static_cast<std::size_t>(options.indentSpaces) * depth);
            }
            return total;
        }
        case Type::Object:
        {
            const Object &members = std::get<Object>(storage_);
            std::size_t total = 2;
            const std::size_t childIndent =
                static_cast<std::size_t>(options.indentSpaces) * (depth + 1);
            bool first = true;
            for (const auto &[key, member] : members)
            {
                if (!first)
                {
                    total = addSaturated(total, 1);
                }
                first = false;
                if (options.pretty)
                {
                    total = addSaturated(total, 1);
                    total = addSaturated(total, childIndent);
                }
                total = addSaturated(total, addSaturated(2, key.size()));
                total = addSaturated(total, 1);
                if (options.pretty)
                {
                    total = addSaturated(total, 1);
                }
                total = addSaturated(
                    total, member.estimatedJsonSize(options, depth + 1));
            }
            if (options.pretty && !members.empty())
            {
                total = addSaturated(total, 1);
                total = addSaturated(
                    total,
                    static_cast<std::size_t>(options.indentSpaces) * depth);
            }
            return total;
        }
    }
    return 0;
}

JsonValue::JsonValue() noexcept : storage_(std::monostate{})
{
}

JsonValue::JsonValue(std::nullptr_t) noexcept : storage_(std::monostate{})
{
}

JsonValue::JsonValue(Type type) : storage_()
{
    switch (type)
    {
        case Type::Null:
            storage_.emplace<std::monostate>();
            break;
        case Type::Bool:
            storage_.emplace<bool>(false);
            break;
        case Type::Int:
            storage_.emplace<int64_t>(0);
            break;
        case Type::UInt:
            storage_.emplace<uint64_t>(0);
            break;
        case Type::Double:
            storage_.emplace<double>(0.0);
            break;
        case Type::String:
            storage_.emplace<std::string>();
            break;
        case Type::Array:
            storage_.emplace<Array>();
            break;
        case Type::Object:
            storage_.emplace<Object>();
            break;
    }
}

JsonValue::JsonValue(const char *value)
    : storage_(std::string(value != nullptr ? value : ""))
{
}

JsonValue::JsonValue(std::string value) : storage_(std::move(value))
{
}

JsonValue::JsonValue(std::string_view value)
    : storage_(std::string(value))
{
}

JsonValue::JsonValue(const JsonValue &other) = default;
JsonValue::JsonValue(JsonValue &&other) noexcept = default;
JsonValue &JsonValue::operator=(const JsonValue &other) = default;
JsonValue &JsonValue::operator=(JsonValue &&other) noexcept = default;
JsonValue::~JsonValue() = default;

const JsonValue &JsonValue::nullSingleton()
{
    static const JsonValue instance;
    return instance;
}

bool JsonValue::tryParse(std::string_view utf8Json,
                         JsonValue &out,
                         std::string *errorOut,
                         const JsonValueParseOptions &options)
{
    drogon::detail::SimdJsonParseOptions bridgeOptions;
    bridgeOptions.maxDepth = options.maxDepth;
    bridgeOptions.maxElements = options.maxElements;
    bridgeOptions.maxBytes = options.maxBytes;
    bridgeOptions.bigintAsDouble = options.bigintAsDouble;
    return drogon::detail::tryParseJsonFastToOwn(utf8Json,
                                                 out,
                                                 errorOut,
                                                 bridgeOptions);
}

bool JsonValue::tryParseOnDemand(std::string_view utf8Json,
                                 JsonValue &out,
                                 std::string *errorOut,
                                 const JsonValueParseOptions &options)
{
    drogon::detail::SimdJsonParseOptions bridgeOptions;
    bridgeOptions.maxDepth = options.maxDepth;
    bridgeOptions.maxElements = options.maxElements;
    bridgeOptions.maxBytes = options.maxBytes;
    bridgeOptions.bigintAsDouble = options.bigintAsDouble;
    return drogon::detail::tryParseJsonFastOnDemand(utf8Json,
                                                    out,
                                                    errorOut,
                                                    bridgeOptions);
}

JsonValue JsonValue::parse(std::string_view utf8Json,
                           std::string *errorOut,
                           const JsonValueParseOptions &options)
{
    JsonValue result;
    (void)tryParse(utf8Json, result, errorOut, options);
    return result;
}

std::string JsonValue::toJsonString(
    const JsonValueWriteOptions &options) const
{
    std::string out;
    writeToString(out, options);
    return out;
}

void JsonValue::writeToString(std::string &out,
                              const JsonValueWriteOptions &options) const
{
    const std::size_t estimate = estimatedJsonSize(options, 0);
    if (estimate > out.capacity() - out.size())
    {
        out.reserve(out.size() + estimate);
    }
    appendJsonTo(out, options, 0);
    if (options.trailingNewline)
    {
        out.push_back('\n');
    }
}

std::string JsonValue::toStyledString() const
{
    JsonValueWriteOptions options;
    options.pretty = true;
    options.trailingNewline = true;
    return toJsonString(options);
}

JsonValue::Type JsonValue::type() const noexcept
{
    switch (storage_.index())
    {
        case 0:
            return Type::Null;
        case 1:
            return Type::Bool;
        case 2:
            return Type::Int;
        case 3:
            return Type::UInt;
        case 4:
            return Type::Double;
        case 5:
            return Type::String;
        case 6:
            return Type::Array;
        default:
            return Type::Object;
    }
}

bool JsonValue::isNull() const noexcept
{
    return type() == Type::Null;
}
bool JsonValue::isBool() const noexcept
{
    return type() == Type::Bool;
}
bool JsonValue::isInt() const noexcept
{
    switch (storage_.index())
    {
        case 2:
        {
            const int64_t v = std::get<int64_t>(storage_);
            return v >= std::numeric_limits<int>::min() &&
                   v <= std::numeric_limits<int>::max();
        }
        case 3:
            return std::get<uint64_t>(storage_) <=
                   static_cast<uint64_t>(std::numeric_limits<int>::max());
        default:
            return false;
    }
}
bool JsonValue::isUInt() const noexcept
{
    switch (storage_.index())
    {
        case 3:
            return std::get<uint64_t>(storage_) <=
                   static_cast<uint64_t>(
                       std::numeric_limits<unsigned int>::max());
        case 2:
        {
            const int64_t v = std::get<int64_t>(storage_);
            return v >= 0 &&
                   static_cast<uint64_t>(v) <=
                       static_cast<uint64_t>(
                           std::numeric_limits<unsigned int>::max());
        }
        default:
            return false;
    }
}
bool JsonValue::isInt64() const noexcept
{
    switch (storage_.index())
    {
        case 2:
            return true;
        case 3:
            return std::get<uint64_t>(storage_) <=
                   static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
        default:
            return false;
    }
}
bool JsonValue::isUInt64() const noexcept
{
    switch (storage_.index())
    {
        case 3:
            return true;
        case 2:
            return std::get<int64_t>(storage_) >= 0;
        default:
            return false;
    }
}
bool JsonValue::isIntegral() const noexcept
{
    return type() == Type::Int || type() == Type::UInt;
}
bool JsonValue::isDouble() const noexcept
{
    return type() == Type::Double;
}
bool JsonValue::isNumeric() const noexcept
{
    return isNumericType(type());
}
bool JsonValue::isString() const noexcept
{
    return type() == Type::String;
}
bool JsonValue::isArray() const noexcept
{
    return type() == Type::Array;
}
bool JsonValue::isObject() const noexcept
{
    return type() == Type::Object;
}
bool JsonValue::isMember(std::string_view key) const
{
    if (!isObject())
    {
        return false;
    }
    return std::get<Object>(storage_).find(key) !=
           std::get<Object>(storage_).end();
}

bool JsonValue::asBool() const
{
    switch (type())
    {
        case Type::Null:
            return false;
        case Type::Bool:
            return std::get<bool>(storage_);
        case Type::Int:
            return asInt64() != 0;
        case Type::UInt:
            return asUInt64() != 0;
        case Type::Double:
            return std::get<double>(storage_) != 0.0;
        default:
            throwTypeError("asBool", "bool/numeric/null");
    }
}

int64_t JsonValue::asInt64() const
{
    switch (type())
    {
        case Type::Null:
            return 0;
        case Type::Bool:
            return std::get<bool>(storage_) ? 1 : 0;
        case Type::Int:
            return std::get<int64_t>(storage_);
        case Type::UInt:
            return static_cast<int64_t>(std::get<uint64_t>(storage_));
        case Type::Double:
        {
            double v = std::get<double>(storage_);
            if (std::isnan(v))
            {
                return 0;
            }
            if (v >= static_cast<double>(std::numeric_limits<int64_t>::max()))
            {
                return std::numeric_limits<int64_t>::max();
            }
            if (v <= static_cast<double>(std::numeric_limits<int64_t>::min()))
            {
                return std::numeric_limits<int64_t>::min();
            }
            return static_cast<int64_t>(v);
        }
        default:
            throwTypeError("asInt64", "numeric/null");
    }
}

uint64_t JsonValue::asUInt64() const
{
    switch (type())
    {
        case Type::Null:
            return 0;
        case Type::Bool:
            return std::get<bool>(storage_) ? 1U : 0U;
        case Type::Int:
            return static_cast<uint64_t>(std::get<int64_t>(storage_));
        case Type::UInt:
            return std::get<uint64_t>(storage_);
        case Type::Double:
        {
            double v = std::get<double>(storage_);
            if (std::isnan(v) || v <= 0.0)
            {
                return 0;
            }
            if (v >= static_cast<double>(std::numeric_limits<uint64_t>::max()))
            {
                return std::numeric_limits<uint64_t>::max();
            }
            return static_cast<uint64_t>(v);
        }
        default:
            throwTypeError("asUInt64", "numeric/null");
    }
}

int JsonValue::asInt() const
{
    return static_cast<int>(asInt64());
}

unsigned int JsonValue::asUInt() const
{
    return static_cast<unsigned int>(asUInt64());
}

double JsonValue::asDouble() const
{
    switch (type())
    {
        case Type::Null:
            return 0.0;
        case Type::Bool:
            return std::get<bool>(storage_) ? 1.0 : 0.0;
        case Type::Int:
            return static_cast<double>(std::get<int64_t>(storage_));
        case Type::UInt:
            return static_cast<double>(std::get<uint64_t>(storage_));
        case Type::Double:
            return std::get<double>(storage_);
        default:
            throwTypeError("asDouble", "numeric/null");
    }
}

float JsonValue::asFloat() const
{
    return static_cast<float>(asDouble());
}

std::string JsonValue::asString() const
{
    switch (type())
    {
        case Type::Null:
            return std::string{};
        case Type::String:
            return std::get<std::string>(storage_);
        default:
            throwTypeError("asString", "string/null");
    }
}

const char *JsonValue::asCString() const
{
    switch (type())
    {
        case Type::Null:
            return "";
        case Type::String:
            return std::get<std::string>(storage_).c_str();
        default:
            throwTypeError("asCString", "string/null");
    }
}

std::string_view JsonValue::asStringView() const
{
    switch (type())
    {
        case Type::Null:
            return std::string_view{};
        case Type::String:
            return std::get<std::string>(storage_);
        default:
            throwTypeError("asStringView", "string/null");
    }
}

const JsonValue &JsonValue::operator[](std::string_view key) const
{
    if (isObject())
    {
        const Object &object = std::get<Object>(storage_);
        const auto it = object.find(key);
        if (it != object.end())
        {
            return it->second;
        }
    }
    return nullSingleton();
}

JsonValue &JsonValue::operator[](std::string_view key)
{
    if (isNull())
    {
        storage_.emplace<Object>();
    }
    if (!isObject())
    {
        throwTypeError("operator[](key)", "object/null");
    }
    Object &object = std::get<Object>(storage_);
    auto it = object.lower_bound(key);
    if (it == object.end() || it->first != key)
        it = object.emplace_hint(it, std::string(key), JsonValue{});
    return it->second;
}

const JsonValue &JsonValue::operator[](int index) const
{
    if (isArray() && index >= 0)
    {
        const Array &array = std::get<Array>(storage_);
        if (static_cast<std::size_t>(index) < array.size())
        {
            return array[static_cast<std::size_t>(index)];
        }
    }
    return nullSingleton();
}

JsonValue &JsonValue::operator[](int index)
{
    if (isNull())
    {
        storage_.emplace<Array>();
    }
    if (!isArray())
    {
        throwTypeError("operator[](index)", "array/null");
    }
    if (index < 0)
    {
        throw std::out_of_range("JsonValue::operator[](index): negative index");
    }
    Array &array = std::get<Array>(storage_);
    const std::size_t idx = static_cast<std::size_t>(index);
    if (idx >= array.size())
    {
        array.resize(idx + 1);
    }
    return array[idx];
}

JsonValue JsonValue::get(std::string_view key,
                         const JsonValue &defaultValue) const
{
    if (isObject())
    {
        const Object &object = std::get<Object>(storage_);
        const auto it = object.find(key);
        if (it != object.end())
        {
            return it->second;
        }
    }
    return defaultValue;
}

JsonValue JsonValue::get(int index, const JsonValue &defaultValue) const
{
    if (isArray() && index >= 0)
    {
        const Array &array = std::get<Array>(storage_);
        if (static_cast<std::size_t>(index) < array.size())
        {
            return array[static_cast<std::size_t>(index)];
        }
    }
    return defaultValue;
}

JsonValue &JsonValue::append(const JsonValue &value)
{
    if (isNull())
    {
        storage_.emplace<Array>();
    }
    if (!isArray())
    {
        throwTypeError("append", "array/null");
    }
    std::get<Array>(storage_).push_back(value);
    return *this;
}

JsonValue &JsonValue::append(JsonValue &&value)
{
    if (isNull())
    {
        storage_.emplace<Array>();
    }
    if (!isArray())
    {
        throwTypeError("append", "array/null");
    }
    std::get<Array>(storage_).push_back(std::move(value));
    return *this;
}

JsonValue &JsonValue::insertOrAssign(std::string_view key, JsonValue &&value)
{
    if (isNull())
    {
        storage_.emplace<Object>();
    }
    if (!isObject())
    {
        throwTypeError("insertOrAssign", "object/null");
    }
    Object &object = std::get<Object>(storage_);
    auto it = object.lower_bound(key);
    if (it == object.end() || it->first != key)
        it = object.emplace_hint(it, std::string(key), std::move(value));
    else
        it->second = std::move(value);
    return it->second;
}

JsonValue &JsonValue::insertOrAssign(std::string_view key,
                                     const JsonValue &value)
{
    JsonValue copy(value);
    return insertOrAssign(key, std::move(copy));
}

void JsonValue::reserveArray(std::size_t count)
{
    if (isNull())
    {
        storage_.emplace<Array>();
    }
    if (!isArray())
    {
        throwTypeError("reserveArray", "array/null");
    }
    std::get<Array>(storage_).reserve(count);
}

std::size_t JsonValue::size() const noexcept
{
    switch (type())
    {
        case Type::String:
            return std::get<std::string>(storage_).size();
        case Type::Array:
            return std::get<Array>(storage_).size();
        case Type::Object:
            return std::get<Object>(storage_).size();
        default:
            return 0;
    }
}

bool JsonValue::empty() const noexcept
{
    switch (type())
    {
        case Type::Null:
            return true;
        case Type::String:
            return std::get<std::string>(storage_).empty();
        case Type::Array:
            return std::get<Array>(storage_).empty();
        case Type::Object:
            return std::get<Object>(storage_).empty();
        default:
            return false;
    }
}

JsonValue::operator bool() const noexcept
{
    return !isNull();
}

std::vector<std::string> JsonValue::getMemberNames() const
{
    std::vector<std::string> names;
    if (isObject())
    {
        const Object &object = std::get<Object>(storage_);
        names.reserve(object.size());
        for (const auto &[key, member] : object)
        {
            (void)member;
            names.push_back(key);
        }
    }
    return names;
}

bool JsonValue::removeMember(std::string_view key)
{
    if (!isObject())
    {
        return false;
    }
    Object &object = std::get<Object>(storage_);
    const auto it = object.find(key);
    if (it == object.end())
    {
        return false;
    }
    object.erase(it);
    return true;
}

void JsonValue::clear()
{
    switch (type())
    {
        case Type::Null:
            return;
        case Type::Array:
            std::get<Array>(storage_).clear();
            return;
        case Type::Object:
            std::get<Object>(storage_).clear();
            return;
        default:
            throwTypeError("clear", "array/object/null");
    }
}

void JsonValue::swapPayload(JsonValue &other)
{
    storage_.swap(other.storage_);
}

void JsonValue::requireObject(const char *what) const
{
    if (!isObject())
    {
        throwTypeError(what, "object");
    }
}

void JsonValue::requireArray(const char *what) const
{
    if (!isArray())
    {
        throwTypeError(what, "array");
    }
}

const JsonValue::Array &JsonValue::elements() const
{
    requireArray("elements");
    return std::get<Array>(storage_);
}

const JsonValue::Object &JsonValue::members() const
{
    requireObject("members");
    return std::get<Object>(storage_);
}
template <bool Const>
typename JsonValue::IteratorT<Const>::reference
JsonValue::IteratorT<Const>::operator*() const
{
    if (std::holds_alternative<ArrayIter>(iter_))
    {
        return *std::get<ArrayIter>(iter_);
    }
    return std::get<ObjectIter>(iter_)->second;
}

template <bool Const>
typename JsonValue::IteratorT<Const> &JsonValue::IteratorT<Const>::operator++()
{
    if (std::holds_alternative<ArrayIter>(iter_))
    {
        ++std::get<ArrayIter>(iter_);
    }
    else
    {
        ++std::get<ObjectIter>(iter_);
    }
    return *this;
}

template <bool Const>
JsonValue::IteratorT<Const> JsonValue::IteratorT<Const>::operator++(int)
{
    IteratorT copy = *this;
    ++(*this);
    return copy;
}

template <bool Const>
typename JsonValue::IteratorT<Const> &JsonValue::IteratorT<Const>::operator--()
{
    if (std::holds_alternative<ArrayIter>(iter_))
    {
        --std::get<ArrayIter>(iter_);
    }
    else
    {
        --std::get<ObjectIter>(iter_);
    }
    return *this;
}

template <bool Const>
JsonValue::IteratorT<Const> JsonValue::IteratorT<Const>::operator--(int)
{
    IteratorT copy = *this;
    --(*this);
    return copy;
}

template <bool Const>
std::string_view JsonValue::IteratorT<Const>::name() const
{
    if (std::holds_alternative<ObjectIter>(iter_))
    {
        return std::get<ObjectIter>(iter_)->first;
    }
    return std::string_view{};
}

JsonValue::iterator JsonValue::begin()
{
    if (isArray())
    {
        return iterator(std::get<Array>(storage_).begin());
    }
    if (isObject())
    {
        return iterator(std::get<Object>(storage_).begin());
    }
    return iterator(Array::iterator{});
}

JsonValue::const_iterator JsonValue::begin() const
{
    return cbegin();
}

JsonValue::const_iterator JsonValue::cbegin() const
{
    if (isArray())
    {
        return const_iterator(std::get<Array>(storage_).cbegin());
    }
    if (isObject())
    {
        return const_iterator(std::get<Object>(storage_).cbegin());
    }
    return const_iterator(Array::const_iterator{});
}

JsonValue::iterator JsonValue::end()
{
    if (isArray())
    {
        return iterator(std::get<Array>(storage_).end());
    }
    if (isObject())
    {
        return iterator(std::get<Object>(storage_).end());
    }
    return iterator(Array::iterator{});
}

JsonValue::const_iterator JsonValue::end() const
{
    return cend();
}

JsonValue::const_iterator JsonValue::cend() const
{
    if (isArray())
    {
        return const_iterator(std::get<Array>(storage_).cend());
    }
    if (isObject())
    {
        return const_iterator(std::get<Object>(storage_).cend());
    }
    return const_iterator(Array::const_iterator{});
}
template class JsonValue::IteratorT<false>;
template class JsonValue::IteratorT<true>;
int JsonValue::compare(const JsonValue &other) const
{
    if (isNumericType(type()) && isNumericType(other.type()))
    {
        return compareNumerics(*this, other);
    }
    if (type() != other.type())
    {
        const int lhsRank = static_cast<int>(type());
        const int rhsRank = static_cast<int>(other.type());
        return (lhsRank > rhsRank) - (lhsRank < rhsRank);
    }
    switch (type())
    {
        case Type::Null:
            return 0;
        case Type::Bool:
        {
            const bool a = asBool();
            const bool b = other.asBool();
            return (a > b) - (a < b);
        }
        case Type::String:
            return std::get<std::string>(storage_).compare(
                std::get<std::string>(other.storage_));
        case Type::Array:
        {
            const Array &a = std::get<Array>(storage_);
            const Array &b = std::get<Array>(other.storage_);
            const std::size_t common = (a.size() < b.size()) ? a.size()
                                                             : b.size();
            for (std::size_t i = 0; i < common; ++i)
            {
                const int c = a[i].compare(b[i]);
                if (c != 0)
                {
                    return c;
                }
            }
            return (a.size() > b.size()) - (a.size() < b.size());
        }
        case Type::Object:
        {
            const Object &a = std::get<Object>(storage_);
            const Object &b = std::get<Object>(other.storage_);
            auto ia = a.begin();
            auto ib = b.begin();
            for (; ia != a.end() && ib != b.end(); ++ia, ++ib)
            {
                const int keyCmp = ia->first.compare(ib->first);
                if (keyCmp != 0)
                {
                    return keyCmp;
                }
                const int valueCmp = ia->second.compare(ib->second);
                if (valueCmp != 0)
                {
                    return valueCmp;
                }
            }
            return (a.size() > b.size()) - (a.size() < b.size());
        }
        default:
            return 0;
    }
}

bool operator==(const JsonValue &lhs, const JsonValue &rhs)
{
    return jsonValuesEqual(lhs, rhs);
}

bool operator!=(const JsonValue &lhs, const JsonValue &rhs)
{
    return !jsonValuesEqual(lhs, rhs);
}

bool operator<(const JsonValue &lhs, const JsonValue &rhs)
{
    return lhs.compare(rhs) < 0;
}

bool operator>(const JsonValue &lhs, const JsonValue &rhs)
{
    return lhs.compare(rhs) > 0;
}

bool operator<=(const JsonValue &lhs, const JsonValue &rhs)
{
    return lhs.compare(rhs) <= 0;
}

bool operator>=(const JsonValue &lhs, const JsonValue &rhs)
{
    return lhs.compare(rhs) >= 0;
}

}
