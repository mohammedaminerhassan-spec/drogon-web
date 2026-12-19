#pragma once
#include <drogon/exports.h>

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace drogon
{

inline constexpr std::size_t kJsonDefaultMaxRetainedBytes =
    (std::numeric_limits<std::size_t>::max)();
DROGON_EXPORT void setDefaultJsonMaxRetainedBytes(std::size_t bytes);
DROGON_EXPORT std::size_t defaultJsonMaxRetainedBytes() noexcept;

struct JsonValueParseOptions
{
    std::size_t maxDepth = 512;
    std::size_t maxElements = 1000000;
    std::size_t maxBytes = 64 * 1024 * 1024;
    bool bigintAsDouble = true;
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

    // Flat sorted object storage: one contiguous vector instead of a
    // std::map node per member. Entries stay sorted by key, so iteration
    // order, comparisons, and serialization match the previous
    // std::map-backed Object exactly, while parsing avoids one heap node
    // per member. The interface mirrors the std::map subset used by
    // drogon and downstream callers. Member definitions live after the
    // class (JsonValue is incomplete inside its own body).
    struct Object
    {
        using value_type = std::pair<std::string, JsonValue>;
        using iterator = typename std::vector<value_type>::iterator;
        using const_iterator =
            typename std::vector<value_type>::const_iterator;
        using size_type = std::size_t;
        using difference_type = std::ptrdiff_t;

        std::vector<value_type> entries;

        bool empty() const noexcept;
        size_type size() const noexcept;
        void clear() noexcept;
        void swap(Object &other);

        iterator begin() noexcept;
        const_iterator begin() const noexcept;
        const_iterator cbegin() const noexcept;
        iterator end() noexcept;
        const_iterator end() const noexcept;
        const_iterator cend() const noexcept;

        iterator find(std::string_view key);
        const_iterator find(std::string_view key) const;
        iterator lower_bound(std::string_view key);
        const_iterator lower_bound(std::string_view key) const;
        iterator upper_bound(std::string_view key);
        const_iterator upper_bound(std::string_view key) const;
        size_type count(std::string_view key) const;
        bool contains(std::string_view key) const;

        JsonValue &at(std::string_view key);
        const JsonValue &at(std::string_view key) const;
        JsonValue &operator[](std::string_view key);
        const JsonValue &operator[](std::string_view key) const;

        template <typename... Args>
        std::pair<iterator, bool> emplace(Args &&...args);
        template <typename... Args>
        iterator emplace_hint(const_iterator hint, Args &&...args);
        std::pair<iterator, bool> insert(const value_type &value);
        std::pair<iterator, bool> insert(value_type &&value);
        template <typename Value>
        std::pair<iterator, bool> insert_or_assign(std::string_view key,
                                                   Value &&value);

        iterator erase(iterator pos);
        iterator erase(const_iterator pos);
        size_type erase(std::string_view key);

        bool operator==(const Object &other) const;
        bool operator!=(const Object &other) const
        {
            return !(*this == other);
        }

        // Bulk build: sorts by key and keeps the last value for duplicate
        // keys (identical to repeated insertOrAssign), then swaps the result
        // in. One sort instead of O(n) shifting per insertion.
        void assignSorted(std::vector<value_type> &&fields);
    };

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
    const JsonValue *find(std::string_view key) const noexcept;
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
    Object &members();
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

// JsonValue::Object definitions (out of line: JsonValue is complete here).

inline bool JsonValue::Object::empty() const noexcept
{
    return entries.empty();
}

inline JsonValue::Object::size_type JsonValue::Object::size() const noexcept
{
    return entries.size();
}

inline void JsonValue::Object::clear() noexcept
{
    entries.clear();
}

inline void JsonValue::Object::swap(Object &other)
{
    entries.swap(other.entries);
}

inline JsonValue::Object::iterator JsonValue::Object::begin() noexcept
{
    return entries.begin();
}

inline JsonValue::Object::const_iterator JsonValue::Object::begin()
    const noexcept
{
    return entries.begin();
}

inline JsonValue::Object::const_iterator JsonValue::Object::cbegin()
    const noexcept
{
    return entries.cbegin();
}

inline JsonValue::Object::iterator JsonValue::Object::end() noexcept
{
    return entries.end();
}

inline JsonValue::Object::const_iterator JsonValue::Object::end() const noexcept
{
    return entries.end();
}

inline JsonValue::Object::const_iterator JsonValue::Object::cend() const noexcept
{
    return entries.cend();
}

inline JsonValue::Object::iterator JsonValue::Object::lower_bound(
    std::string_view key)
{
    return std::lower_bound(
        entries.begin(),
        entries.end(),
        key,
        [](const value_type &entry, std::string_view k) {
            return entry.first < k;
        });
}

inline JsonValue::Object::const_iterator JsonValue::Object::lower_bound(
    std::string_view key) const
{
    return std::lower_bound(
        entries.begin(),
        entries.end(),
        key,
        [](const value_type &entry, std::string_view k) {
            return entry.first < k;
        });
}

inline JsonValue::Object::iterator JsonValue::Object::upper_bound(
    std::string_view key)
{
    size_type lo = 0;
    size_type hi = entries.size();
    while (lo < hi)
    {
        const size_type mid = lo + (hi - lo) / 2;
        if (entries[mid].first <= key)
        {
            lo = mid + 1;
        }
        else
        {
            hi = mid;
        }
    }
    return entries.begin() + static_cast<difference_type>(lo);
}

inline JsonValue::Object::const_iterator JsonValue::Object::upper_bound(
    std::string_view key) const
{
    size_type lo = 0;
    size_type hi = entries.size();
    while (lo < hi)
    {
        const size_type mid = lo + (hi - lo) / 2;
        if (entries[mid].first <= key)
        {
            lo = mid + 1;
        }
        else
        {
            hi = mid;
        }
    }
    return entries.begin() + static_cast<difference_type>(lo);
}

inline JsonValue::Object::iterator JsonValue::Object::find(
    std::string_view key)
{
    const auto it = lower_bound(key);
    return (it != end() && it->first == key) ? it : end();
}

inline JsonValue::Object::const_iterator JsonValue::Object::find(
    std::string_view key) const
{
    const auto it = lower_bound(key);
    return (it != end() && it->first == key) ? it : end();
}

inline JsonValue::Object::size_type JsonValue::Object::count(
    std::string_view key) const
{
    return find(key) != end() ? 1 : 0;
}

inline bool JsonValue::Object::contains(std::string_view key) const
{
    return find(key) != end();
}

inline JsonValue &JsonValue::Object::at(std::string_view key)
{
    const auto it = find(key);
    if (it == end())
    {
        throw std::out_of_range("JsonValue::Object::at: key not found");
    }
    return it->second;
}

inline const JsonValue &JsonValue::Object::at(std::string_view key) const
{
    const auto it = find(key);
    if (it == end())
    {
        throw std::out_of_range("JsonValue::Object::at: key not found");
    }
    return it->second;
}

inline JsonValue &JsonValue::Object::operator[](std::string_view key)
{
    const auto it = lower_bound(key);
    if (it != end() && it->first == key)
    {
        return it->second;
    }
    return entries.emplace(it, std::string(key), JsonValue{})->second;
}

inline const JsonValue &JsonValue::Object::operator[](std::string_view key) const
{
    return at(key);
}

template <typename... Args>
inline std::pair<JsonValue::Object::iterator, bool>
JsonValue::Object::emplace(Args &&...args)
{
    value_type entry(std::forward<Args>(args)...);
    auto it = lower_bound(entry.first);
    if (it != end() && it->first == entry.first)
    {
        return {it, false};
    }
    auto inserted = entries.emplace(it, std::move(entry));
    return {inserted, true};
}

template <typename... Args>
inline JsonValue::Object::iterator JsonValue::Object::emplace_hint(
    const_iterator /*hint*/,
    Args &&...args)
{
    value_type entry(std::forward<Args>(args)...);
    auto it = lower_bound(entry.first);
    if (it != end() && it->first == entry.first)
    {
        return it;
    }
    return entries.emplace(it, std::move(entry));
}

inline std::pair<JsonValue::Object::iterator, bool>
JsonValue::Object::insert(const value_type &value)
{
    return emplace(value);
}

inline std::pair<JsonValue::Object::iterator, bool>
JsonValue::Object::insert(value_type &&value)
{
    return emplace(std::move(value));
}

template <typename Value>
inline std::pair<JsonValue::Object::iterator, bool>
JsonValue::Object::insert_or_assign(std::string_view key, Value &&value)
{
    auto it = lower_bound(key);
    if (it != end() && it->first == key)
    {
        it->second = JsonValue(std::forward<Value>(value));
        return {it, false};
    }
    auto inserted = entries.emplace(it,
                                    std::string(key),
                                    JsonValue(std::forward<Value>(value)));
    return {inserted, true};
}

inline JsonValue::Object::iterator JsonValue::Object::erase(iterator pos)
{
    return entries.erase(pos);
}

inline JsonValue::Object::iterator JsonValue::Object::erase(const_iterator pos)
{
    return entries.erase(entries.begin() + (pos - cbegin()));
}

inline JsonValue::Object::size_type JsonValue::Object::erase(
    std::string_view key)
{
    const auto it = find(key);
    if (it == end())
    {
        return 0;
    }
    entries.erase(it);
    return 1;
}

inline bool JsonValue::Object::operator==(const Object &other) const
{
    return entries == other.entries;
}

inline void JsonValue::Object::assignSorted(std::vector<value_type> &&fields)
{
    std::stable_sort(
        fields.begin(),
        fields.end(),
        [](const value_type &lhs, const value_type &rhs) {
            return lhs.first < rhs.first;
        });
    size_type write = 0;
    for (size_type read = 0; read < fields.size();)
    {
        size_type last = read;
        while (last + 1 < fields.size() &&
               fields[last + 1].first == fields[read].first)
        {
            ++last;
        }
        if (write != last)
        {
            fields[write] = std::move(fields[last]);
        }
        ++write;
        read = last + 1;
    }
    fields.resize(write);
    entries.swap(fields);
}

}
