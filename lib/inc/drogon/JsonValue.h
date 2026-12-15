#pragma once
#include <drogon/exports.h>

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>

namespace drogon
{

// Sentinel for JsonValueParseOptions::maxRetainedBytes: resolve to the
// process-wide default (see below) at parse time instead of the value
// frozen when the options object was constructed.
inline constexpr std::size_t kJsonDefaultMaxRetainedBytes =
    (std::numeric_limits<std::size_t>::max)();
// Process-wide retained-parser ceiling used when options carry the
// sentinel above. Initially 8 MiB. An explicit per-options value
// (including zero) always wins over this default.
DROGON_EXPORT void setDefaultJsonMaxRetainedBytes(std::size_t bytes);
DROGON_EXPORT std::size_t defaultJsonMaxRetainedBytes() noexcept;

struct JsonValueParseOptions
{
    // simdjson allocates depth-proportional stack buffers from this
    // value, capped at 65536 inside the bridge (its own hard limit is
    // far higher). Raising that cap would let a caller force large
    // allocations through options alone, so it is a deliberate
    // denial-of-service decision, not a constant to tune casually.
    // Documents nested deeper than the cap fail inside simdjson even
    // when maxDepth allows more.
    std::size_t maxDepth = 512;
    std::size_t maxElements = 1000000;
    std::size_t maxBytes = 64 * 1024 * 1024;
    bool bigintAsDouble = true;
    // Retained thread-local parser buffers are trimmed back to this
    // bound after each parse. Zero disables trimming (grow-only
    // retention). The default sentinel resolves to
    // defaultJsonMaxRetainedBytes() at parse time.
    std::size_t maxRetainedBytes = kJsonDefaultMaxRetainedBytes;
};

struct JsonValueWriteOptions
{
    enum class FloatPrecisionType
    {
        SignificantDigits,
        DecimalPlaces
    };
    bool emitUTF8 = false;
    unsigned precision = 17;
    FloatPrecisionType precisionType = FloatPrecisionType::SignificantDigits;
    bool trailingNewline = false;
    bool pretty = false;
    unsigned indentSpaces = 2;
    static JsonValueWriteOptions fastWriterDefaults()
    {
        JsonValueWriteOptions options;
        options.trailingNewline = true;
        return options;
    }
};

class DROGON_EXPORT JsonValue
{
  public:
    enum class Type
    {
        Null = 0,
        Int,
        UInt,
        Double,
        Bool,
        String,
        Array,
        Object
    };

    using Array = std::vector<JsonValue>;
    using Object = std::map<std::string, JsonValue, std::less<>>;

    JsonValue() noexcept;
    JsonValue(std::nullptr_t) noexcept;
    JsonValue(Type type);
    template <typename T>
        requires std::same_as<T, bool>
    JsonValue(T value) noexcept : storage_(static_cast<bool>(value))
    {
    }

    template <typename T>
        requires(std::integral<T> && !std::same_as<T, bool>)
    JsonValue(T value) : storage_()
    {
        if constexpr (std::is_unsigned_v<T>)
        {
            storage_.emplace<uint64_t>(static_cast<uint64_t>(value));
        }
        else
        {
            storage_.emplace<int64_t>(static_cast<int64_t>(value));
        }
    }

    template <typename T>
        requires std::floating_point<T>
    JsonValue(T value) noexcept
        : storage_(static_cast<double>(value))
    {
    }

    JsonValue(const char *value);
    JsonValue(std::string value);
    JsonValue(std::string_view value);

    JsonValue(const JsonValue &other);
    JsonValue(JsonValue &&other) noexcept;
    JsonValue &operator=(const JsonValue &other);
    JsonValue &operator=(JsonValue &&other) noexcept;
    ~JsonValue();
    static bool tryParse(std::string_view utf8Json,
                         JsonValue &out,
                         std::string *errorOut = nullptr,
                         const JsonValueParseOptions &options = {});
    static JsonValue parse(std::string_view utf8Json,
                           std::string *errorOut = nullptr,
                           const JsonValueParseOptions &options = {});
    static bool tryParseOnDemand(std::string_view utf8Json,
                                 JsonValue &out,
                                 std::string *errorOut = nullptr,
                                 const JsonValueParseOptions &options = {});
    std::string toJsonString(
        const JsonValueWriteOptions &options = {}) const;
    void writeToString(std::string &out,
                       const JsonValueWriteOptions &options = {}) const;
    std::string toStyledString() const;
    Type type() const noexcept;
    bool isNull() const noexcept;
    bool isBool() const noexcept;
    bool isInt() const noexcept;
    bool isUInt() const noexcept;
    bool isInt64() const noexcept;
    bool isUInt64() const noexcept;
    bool isIntegral() const noexcept;
    bool isDouble() const noexcept;
    bool isNumeric() const noexcept;
    bool isString() const noexcept;
    bool isArray() const noexcept;
    bool isObject() const noexcept;
    bool isMember(std::string_view key) const;
    // Zero-copy member lookup: nullptr when this is not an object or
    // the key is absent. Prefer this over get(key, default) +
    // asString() on hot paths to avoid deep copies.
    const JsonValue *find(std::string_view key) const noexcept;
    // Mutable counterpart of operator[](key): a null value becomes
    // an object and a missing member is default-inserted; throws
    // std::runtime_error for other non-object values.
    JsonValue &find(std::string_view key);
    bool asBool() const;
    int asInt() const;
    int64_t asInt64() const;
    unsigned int asUInt() const;
    uint64_t asUInt64() const;
    double asDouble() const;
    float asFloat() const;
    std::string asString() const;
    const char *asCString() const;
    std::string_view asStringView() const;
    const JsonValue &operator[](std::string_view key) const;
    JsonValue &operator[](std::string_view key);
    const JsonValue &operator[](int index) const;
    JsonValue &operator[](int index);
    template <typename T>
        requires(std::integral<T> && !std::same_as<T, bool> &&
                 !std::same_as<T, int>)
    const JsonValue &operator[](T index) const
    {
        if constexpr (std::is_signed_v<T>)
        {
            if (index < 0)
            {
                return nullSingleton();
            }
        }
        if (static_cast<uint64_t>(index) >
            static_cast<uint64_t>((std::numeric_limits<int>::max)()))
        {
            return nullSingleton();
        }
        return operator[](static_cast<int>(index));
    }
    template <typename T>
        requires(std::integral<T> && !std::same_as<T, bool> &&
                 !std::same_as<T, int>)
    JsonValue &operator[](T index)
    {
        if constexpr (std::is_signed_v<T>)
        {
            if (index < 0)
            {
                throw std::out_of_range(
                    "JsonValue::operator[](index): negative index");
            }
        }
        if (static_cast<uint64_t>(index) >
            static_cast<uint64_t>((std::numeric_limits<int>::max)()))
        {
            throw std::out_of_range(
                "JsonValue::operator[](index): index out of range");
        }
        return operator[](static_cast<int>(index));
    }
    JsonValue get(std::string_view key, const JsonValue &defaultValue) const;
    JsonValue get(int index, const JsonValue &defaultValue) const;
    JsonValue &append(const JsonValue &value);
    JsonValue &append(JsonValue &&value);
    JsonValue &insertOrAssign(std::string_view key, JsonValue &&value);
    JsonValue &insertOrAssign(std::string_view key, const JsonValue &value);
    void reserveArray(std::size_t count);
    std::size_t size() const noexcept;
    bool empty() const noexcept;
    explicit operator bool() const noexcept;
    std::vector<std::string> getMemberNames() const;
    bool removeMember(std::string_view key);
    void clear();
    void swapPayload(JsonValue &other);
    const Array &elements() const;
    const Object &members() const;
    template <bool Const>
    class IteratorT
    {
        using ArrayIter =
            std::conditional_t<Const, typename Array::const_iterator,
                               typename Array::iterator>;
        using ObjectIter =
            std::conditional_t<Const, typename Object::const_iterator,
                               typename Object::iterator>;
        std::variant<ArrayIter, ObjectIter> iter_;

      public:
        using iterator_category = std::bidirectional_iterator_tag;
        using difference_type = std::ptrdiff_t;
        using value_type = JsonValue;
        using reference =
            std::conditional_t<Const, const JsonValue &, JsonValue &>;
        using pointer =
            std::conditional_t<Const, const JsonValue *, JsonValue *>;

        IteratorT() = default;
        explicit IteratorT(ArrayIter iter) noexcept
            : iter_(iter)
        {
        }
        explicit IteratorT(ObjectIter iter) noexcept
            : iter_(iter)
        {
        }

        reference operator*() const;
        pointer operator->() const
        {
            return &(**this);
        }
        IteratorT &operator++();
        IteratorT operator++(int);
        IteratorT &operator--();
        IteratorT operator--(int);
        bool operator==(const IteratorT &other) const
        {
            return iter_ == other.iter_;
        }
        bool operator!=(const IteratorT &other) const
        {
            return !(*this == other);
        }
        std::string_view name() const;
    };
    using iterator = IteratorT<false>;
    using const_iterator = IteratorT<true>;

    iterator begin();
    const_iterator begin() const;
    const_iterator cbegin() const;
    iterator end();
    const_iterator end() const;
    const_iterator cend() const;
    friend bool operator==(const JsonValue &lhs, const JsonValue &rhs);
    friend bool operator!=(const JsonValue &lhs, const JsonValue &rhs);
    friend bool operator<(const JsonValue &lhs, const JsonValue &rhs);
    friend bool operator>(const JsonValue &lhs, const JsonValue &rhs);
    friend bool operator<=(const JsonValue &lhs, const JsonValue &rhs);
    friend bool operator>=(const JsonValue &lhs, const JsonValue &rhs);
    int compare(const JsonValue &other) const;

    static const JsonValue &nullSingleton();

  private:
    using Storage = std::variant<std::monostate, bool, int64_t, uint64_t,
                                 double, std::string, Array, Object>;
    Storage storage_;

    void requireObject(const char *what) const;
    void requireArray(const char *what) const;
    void appendJsonTo(std::string &out,
                      const JsonValueWriteOptions &options,
                      std::size_t depth) const;
};

}
