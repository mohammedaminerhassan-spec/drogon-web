#pragma once
#include <drogon/JsonValue.h>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace drogon::detail
{

enum class JsonKind
{
    Null,
    Bool,
    Number,
    String,
    Array,
    Object,
    Unknown
};
enum class JsonNumberKind
{
    SignedInteger,
    UnsignedInteger,
    FloatingPoint,
    BigInt
};
struct JsonNumberInfo
{
    JsonNumberKind kind{JsonNumberKind::FloatingPoint};
    int64_t signedValue{0};
    uint64_t unsignedValue{0};
    double doubleValue{0.0};
};

// Cursor over one On-Demand document. The reader owns a padded copy of
// the input plus the document handle, and borrows the thread-local
// On-Demand parser only for the duration of one bind. Consumption is
// depth-first through enter/next/leave calls, exactly like the bridge
// materialization walk: an iterator advance skips a value that was not
// consumed, so unknown fields may be passed over. A reader is not
// reentrant: opening a second reader on the same thread while one is
// open fails instead of corrupting the shared parser state. String
// views returned by asString and fieldName point into parser-owned
// scratch and stay valid only until the next string read on this
// reader; copy them (the string and map traits below already do).
class DROGON_EXPORT JsonReader
{
  public:
    struct Impl;
    JsonReader() noexcept;
    ~JsonReader();
    JsonReader(const JsonReader &) = delete;
    JsonReader &operator=(const JsonReader &) = delete;
    JsonReader(JsonReader &&) noexcept;
    JsonReader &operator=(JsonReader &&) noexcept;
    bool isOpen() const noexcept
    {
        return impl_ != nullptr;
    }
    bool failed() const noexcept;
    const std::string &error() const;
    bool failWith(std::string message);
    JsonKind kind() const noexcept;
    bool isNull() const noexcept
    {
        return kind() == JsonKind::Null;
    }
    bool isBool() const noexcept
    {
        return kind() == JsonKind::Bool;
    }
    bool isNumber() const noexcept
    {
        return kind() == JsonKind::Number;
    }
    bool isString() const noexcept
    {
        return kind() == JsonKind::String;
    }
    bool isArray() const noexcept
    {
        return kind() == JsonKind::Array;
    }
    bool isObject() const noexcept
    {
        return kind() == JsonKind::Object;
    }
    bool numberInfo(JsonNumberInfo &out);
    bool asBool(bool &out);
    bool asInt64(int64_t &out);
    bool asUint64(uint64_t &out);
    bool asDouble(double &out);
    bool asString(std::string_view &out);
    bool asJsonValue(JsonValue &out);
    bool enterArray();
    bool nextArrayElement();
    bool leaveArray();
    bool enterObject();
    bool nextObjectField();
    bool leaveObject();
    std::string_view fieldName() const;
    // Random access: rescans the current object for the field through
    // simdjson find_field_unordered and positions the cursor on its
    // value, pushing the parent object so leaveField() restores it
    // for the next lookup. Returns false without setting the failure
    // state when the field is absent. Do not mix with sequential
    // nextObjectField iteration on the same node. Only the found node
    // is counted; skipped sibling subtrees are not visited.
    bool findField(std::string_view name);
    bool leaveField();
    bool finish();

  private:
    std::unique_ptr<Impl> impl_;
    friend bool openJsonReader(std::string_view,
                               const JsonValueParseOptions &,
                               JsonReader &,
                               std::string *);
};
DROGON_EXPORT bool openJsonReader(std::string_view utf8Json,
                                  const JsonValueParseOptions &options,
                                  JsonReader &reader,
                                  std::string *errorOut);

inline bool failJsonTypeMismatch(JsonReader &reader, const char *expected)
{
    std::string message{"json binding: type mismatch, expected "};
    message.append(expected);
    return reader.failWith(std::move(message));
}
inline bool failJsonOutOfRange(JsonReader &reader)
{
    return reader.failWith(
        std::string{"json binding: integer out of range"});
}

// Deserialization traits, mirroring JsonSerializeTraits for writing.
// The primary template is intentionally undefined: a user type binds
// only through an explicit specialization. A specialization provides
//   static bool read(JsonReader &reader, T &out)
// and reports failure by returning false (reader.error() describes it).
//
// Worked example (specialize in namespace drogon::detail):
//
// struct Point { int x{}; int y{}; };
// namespace drogon::detail {
// template <>
// struct JsonDeserializeTraits<Point> {
//     static bool read(JsonReader &reader, Point &out)
//     {
//         if (!reader.enterObject())
//             return false;
//         Point tmp{};
//         bool hasX = false;
//         bool hasY = false;
//         while (reader.nextObjectField())
//         {
//             const std::string name{reader.fieldName()};
//             if (name == "x")
//                 hasX = JsonDeserializeTraits<int>::read(reader, tmp.x);
//             else if (name == "y")
//                 hasY = JsonDeserializeTraits<int>::read(reader, tmp.y);
//             if (reader.failed())
//                 return false;
//         }
//         if (reader.failed() || !reader.leaveObject())
//             return false;
//         if (!hasX)
//             return reader.failWith("json binding: missing field x");
//         if (!hasY)
//             return reader.failWith("json binding: missing field y");
//         out = std::move(tmp);
//         return true;
//     }
// };
// }  // namespace drogon::detail
//
// Unknown fields are skipped by advancing the iterator. Copy
// fieldName() into a string before reading the field value, because
// the name view shares scratch storage with value strings.
template <typename T>
struct JsonDeserializeTraits;

template <>
struct JsonDeserializeTraits<bool>
{
    static bool read(JsonReader &reader, bool &out)
    {
        if (!reader.isBool())
            return failJsonTypeMismatch(reader, "bool");
        return reader.asBool(out);
    }
};
template <>
struct JsonDeserializeTraits<double>
{
    static bool read(JsonReader &reader, double &out)
    {
        JsonNumberInfo info;
        if (!reader.numberInfo(info))
            return false;
        out = info.doubleValue;
        return true;
    }
};
template <>
struct JsonDeserializeTraits<float>
{
    static bool read(JsonReader &reader, float &out)
    {
        JsonNumberInfo info;
        if (!reader.numberInfo(info))
            return false;
        if (info.doubleValue >
                static_cast<double>((std::numeric_limits<float>::max)()) ||
            info.doubleValue <
                -static_cast<double>((std::numeric_limits<float>::max)()))
        {
            return failJsonOutOfRange(reader);
        }
        out = static_cast<float>(info.doubleValue);
        return true;
    }
};
template <typename T>
    requires(std::integral<T> && !std::same_as<T, bool>)
struct JsonDeserializeTraits<T>
{
    static bool read(JsonReader &reader, T &out)
    {
        JsonNumberInfo info;
        if (!reader.numberInfo(info))
            return false;
        switch (info.kind)
        {
            case JsonNumberKind::SignedInteger:
            {
                const int64_t value = info.signedValue;
                if constexpr (std::is_signed_v<T>)
                {
                    if (value <
                            static_cast<int64_t>(
                                (std::numeric_limits<T>::min)()) ||
                        value > static_cast<int64_t>(
                                    (std::numeric_limits<T>::max)()))
                    {
                        return failJsonOutOfRange(reader);
                    }
                    out = static_cast<T>(value);
                }
                else
                {
                    if (value < 0)
                    {
                        return failJsonOutOfRange(reader);
                    }
                    const uint64_t uvalue = static_cast<uint64_t>(value);
                    if (uvalue > static_cast<uint64_t>(
                                     (std::numeric_limits<T>::max)()))
                    {
                        return failJsonOutOfRange(reader);
                    }
                    out = static_cast<T>(uvalue);
                }
                return true;
            }
            case JsonNumberKind::UnsignedInteger:
            {
                const uint64_t value = info.unsignedValue;
                if (value > static_cast<uint64_t>(
                                (std::numeric_limits<T>::max)()))
                {
                    return failJsonOutOfRange(reader);
                }
                out = static_cast<T>(value);
                return true;
            }
            case JsonNumberKind::BigInt:
                return failJsonOutOfRange(reader);
            case JsonNumberKind::FloatingPoint:
                return failJsonTypeMismatch(reader, "integer");
        }
        return failJsonTypeMismatch(reader, "integer");
    }
};
template <>
struct JsonDeserializeTraits<std::string>
{
    static bool read(JsonReader &reader, std::string &out)
    {
        if (!reader.isString())
            return failJsonTypeMismatch(reader, "string");
        std::string_view text;
        if (!reader.asString(text))
            return false;
        out.assign(text);
        return true;
    }
};
template <>
struct JsonDeserializeTraits<JsonValue>
{
    static bool read(JsonReader &reader, JsonValue &out)
    {
        return reader.asJsonValue(out);
    }
};
template <typename T>
struct JsonDeserializeTraits<std::vector<T>>
{
    static bool read(JsonReader &reader, std::vector<T> &out)
    {
        if (!reader.enterArray())
            return false;
        std::vector<T> tmp;
        while (reader.nextArrayElement())
        {
            T elem{};
            if (!JsonDeserializeTraits<T>::read(reader, elem))
                return false;
            tmp.push_back(std::move(elem));
        }
        if (reader.failed() || !reader.leaveArray())
            return false;
        out = std::move(tmp);
        return true;
    }
};
template <typename T>
struct JsonDeserializeTraits<std::map<std::string, T>>
{
    static bool read(JsonReader &reader, std::map<std::string, T> &out)
    {
        if (!reader.enterObject())
            return false;
        std::map<std::string, T> tmp;
        while (reader.nextObjectField())
        {
            std::string key{reader.fieldName()};
            T value{};
            if (!JsonDeserializeTraits<T>::read(reader, value))
                return false;
            tmp.insert_or_assign(std::move(key), std::move(value));
        }
        if (reader.failed() || !reader.leaveObject())
            return false;
        out = std::move(tmp);
        return true;
    }
};
template <typename T>
struct JsonDeserializeTraits<std::unordered_map<std::string, T>>
{
    static bool read(JsonReader &reader,
                     std::unordered_map<std::string, T> &out)
    {
        if (!reader.enterObject())
            return false;
        std::unordered_map<std::string, T> tmp;
        while (reader.nextObjectField())
        {
            std::string key{reader.fieldName()};
            T value{};
            if (!JsonDeserializeTraits<T>::read(reader, value))
                return false;
            tmp.insert_or_assign(std::move(key), std::move(value));
        }
        if (reader.failed() || !reader.leaveObject())
            return false;
        out = std::move(tmp);
        return true;
    }
};
template <typename T>
struct JsonDeserializeTraits<std::optional<T>>
{
    static bool read(JsonReader &reader, std::optional<T> &out)
    {
        if (reader.isNull())
        {
            out.reset();
            return true;
        }
        T tmp{};
        if (!JsonDeserializeTraits<T>::read(reader, tmp))
            return false;
        out.emplace(std::move(tmp));
        return true;
    }
};

}  // namespace drogon::detail

namespace drogon
{

// Bind one JSON document to T through the On-Demand reader. On failure
// out is left untouched when T is default-initializable (the value is
// built in a temporary and moved out only after the whole document
// validates); otherwise the traits write into out directly and a
// failure may leave it partially written. Container and optional
// traits assign only on success at their own level either way.
template <typename T>
bool tryParseJsonAs(std::string_view utf8Json,
                    T &out,
                    JsonValueParseOptions *options = nullptr,
                    std::string *errorOut = nullptr)
{
    if (errorOut != nullptr)
    {
        errorOut->clear();
    }
    const JsonValueParseOptions effectiveOptions =
        options != nullptr ? *options : JsonValueParseOptions{};
    detail::JsonReader reader;
    if (!detail::openJsonReader(utf8Json, effectiveOptions, reader,
                                errorOut))
    {
        return false;
    }
    const auto failWithReaderError = [&]() {
        if (errorOut != nullptr && errorOut->empty())
        {
            *errorOut = reader.error();
        }
        return false;
    };
    if constexpr (std::default_initializable<T>)
    {
        T temporary{};
        if (!detail::JsonDeserializeTraits<T>::read(reader, temporary) ||
            !reader.finish())
        {
            return failWithReaderError();
        }
        out = std::move(temporary);
        return true;
    }
    else
    {
        if (!detail::JsonDeserializeTraits<T>::read(reader, out) ||
            !reader.finish())
        {
            return failWithReaderError();
        }
        return true;
    }
}

}  // namespace drogon
