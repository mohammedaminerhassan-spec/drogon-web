#pragma once

#include <drogon/exports.h>
#include <string_view>
#include <drogon/orm/ArrayParser.h>
#include <drogon/orm/Result.h>
#include <drogon/orm/Row.h>
#include <ultrantor/utils/Logger.h>
#if __cplusplus >= 201703L
#include <charconv>
#endif
#include <cstdlib>
#include <cstring>
#include <system_error>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <type_traits>
#include <vector>
#ifdef __linux__
#include <arpa/inet.h>
#endif

namespace drogon
{
namespace orm
{
class DROGON_EXPORT Field
{
  public:
    using SizeType = unsigned long;
    const char *name() const;
    bool isNull() const;
    const char *c_str() const;
    size_t length() const
    {
        return result_.getLength(row_, column_);
    }
    std::string_view valueView() const noexcept
    {
        const char *value = result_.getValue(row_, column_);
        if (value == nullptr || isNull())
        {
            return std::string_view{};
        }
        return std::string_view{value, result_.getLength(row_, column_)};
    }
    std::string_view asStringView() const noexcept
    {
        return valueView();
    }

    SqlType sqlType() const noexcept
    {
        return result_.getSqlType(column_);
    }
    const std::string &nativeTypeName() const noexcept
    {
        return result_.getNativeTypeName(column_);
    }
    int columnLength() const noexcept
    {
        return result_.getColumnLength(column_);
    }
    int precision() const noexcept
    {
        return result_.getPrecision(column_);
    }
    int scale() const noexcept
    {
        return result_.getScale(column_);
    }
    bool isNullable() const noexcept
    {
        return result_.isNullable(column_);
    }
    bool isUnsigned() const noexcept
    {
        return result_.isUnsigned(column_);
    }
    template <typename T>
    T as() const
    {
        if (isNull())
            return T();
        auto data_ = result_.getValue(row_, column_);
        if (data_ == nullptr)
            return T();
        return parseNumeric<T>(data_, result_.getLength(row_, column_));
    }
    ArrayParser getArrayParser() const
    {
        return ArrayParser(result_.getValue(row_, column_));
    }

    template <typename T>
    std::vector<std::shared_ptr<T>> asArray() const
    {
        std::vector<std::shared_ptr<T>> ret;
        auto arrParser = getArrayParser();
        while (1)
        {
            auto arrVal = arrParser.getNext();
            if (arrVal.first == ArrayParser::juncture::done)
            {
                break;
            }
            if (arrVal.first == ArrayParser::juncture::string_value)
            {
                ret.push_back(
                    std::make_shared<T>(parseNumeric<T>(
                        arrVal.second.c_str(), arrVal.second.size())));
            }
            else if (arrVal.first == ArrayParser::juncture::null_value)
            {
                ret.push_back(std::shared_ptr<T>());
            }
        }
        return ret;
    }

  protected:
    Result::SizeType row_;
    long column_;
    friend class Row;
    Field(const Row &row, Row::SizeType columnNum) noexcept;

  private:
    template <typename T>
    static bool tryParseFull(const char *data, size_t len, T &out) noexcept
    {
#if defined(__cpp_lib_to_chars) && __cpp_lib_to_chars >= 201611L &&   \
    (!defined(__GLIBCXX__) || __GLIBCXX__ >= 20210420) &&             \
    (!defined(_LIBCPP_VERSION) || _LIBCPP_VERSION >= 170000)
        if (data == nullptr)
        {
            return false;
        }
        const char *const begin = data;
        const char *const end = begin + len;
        if (begin == end)
        {
            return false;
        }
        const auto result = std::from_chars(begin, end, out);
        return result.ec == std::errc() && result.ptr == end;
#else
        (void)data;
        (void)len;
        (void)out;
        return false;
#endif
    }

    template <typename T>
    static T parseNumeric(const char *data, size_t len)
    {
        if (data == nullptr)
            return T();
        if constexpr (std::is_integral_v<T> && sizeof(T) <= sizeof(long long) &&
                      !std::is_same_v<T, bool> &&
                      !std::is_same_v<T, char> &&
                      !std::is_same_v<T, signed char> &&
                      !std::is_same_v<T, unsigned char> &&
                      !std::is_same_v<T, wchar_t> &&
                      !std::is_same_v<T, char16_t> &&
                      !std::is_same_v<T, char32_t>)
        {
            if constexpr (std::is_signed_v<T>)
            {
                T fast{};
                if (tryParseFull(data, len, fast))
                {
                    return fast;
                }
                const long long parsed = std::strtoll(data, nullptr, 10);
                if (parsed > static_cast<long long>(
                                 (std::numeric_limits<T>::max)()))
                {
                    return (std::numeric_limits<T>::max)();
                }
                if (parsed < static_cast<long long>(
                                 (std::numeric_limits<T>::min)()))
                {
                    return (std::numeric_limits<T>::min)();
                }
                return static_cast<T>(parsed);
            }
            else
            {
                T fast{};
                if (tryParseFull(data, len, fast))
                {
                    return fast;
                }
                const unsigned long long parsed =
                    std::strtoull(data, nullptr, 10);
                if (parsed > static_cast<unsigned long long>(
                                 (std::numeric_limits<T>::max)()))
                {
                    return (std::numeric_limits<T>::max)();
                }
                return static_cast<T>(parsed);
            }
        }
        else if constexpr (std::is_floating_point_v<T>)
        {
            if constexpr (std::is_same_v<T, float> ||
                          std::is_same_v<T, double>)
            {
                T fast{};
                if (tryParseFull(data, len, fast))
                {
                    return fast;
                }
            }
            return static_cast<T>(std::strtod(data, nullptr));
        }
        else
        {
            T value = T();
            try
            {
                std::stringstream ss{std::string(data, len)};
                ss >> value;
            }
            catch (...)
            {
                LOG_DEBUG << "Type error";
            }
            return value;
        }
    }

    const Result result_;
};

template <>
DROGON_EXPORT std::string Field::as<std::string>() const;
template <>
DROGON_EXPORT const char *Field::as<const char *>() const;
template <>
DROGON_EXPORT char *Field::as<char *>() const;
template <>
DROGON_EXPORT std::vector<char> Field::as<std::vector<char>>() const;

template <>
inline std::string_view Field::as<std::string_view>() const
{
    auto first = result_.getValue(row_, column_);
    if (first == nullptr)
    {
        return std::string_view{};
    }
    auto length = result_.getLength(row_, column_);
    return {first, length};
}

template <>
inline float Field::as<float>() const
{
    if (isNull())
        return 0.0;
    const auto *data = result_.getValue(row_, column_);
    float fast{};
    if (tryParseFull(data, result_.getLength(row_, column_), fast))
    {
        return fast;
    }
    return static_cast<float>(std::strtod(data, nullptr));
}

template <>
inline double Field::as<double>() const
{
    if (isNull())
        return 0.0;
    const auto *data = result_.getValue(row_, column_);
    double fast{};
    if (tryParseFull(data, result_.getLength(row_, column_), fast))
    {
        return fast;
    }
    return std::strtod(data, nullptr);
}

template <>
inline bool Field::as<bool>() const
{
    if (result_.getLength(row_, column_) != 1)
    {
        return false;
    }
    auto value = result_.getValue(row_, column_);
    if (value == nullptr)
    {
        return false;
    }
    if (*value == 't' || *value == '1')
        return true;
    return false;
}

// NOTE: as<int> and as<unsigned int> intentionally have NO specializations
// here: the generic as<T> template (defined above, via parseNumeric) clamps
// out-of-range values — like as<long>/as<long long> do — instead of throwing
// std::invalid_argument/std::out_of_range, so result-row conversion cannot
// throw from an async callback and strand a future/coroutine.

template <>
inline long Field::as<long>() const
{
    if (isNull())
        return 0;
    const auto *data = result_.getValue(row_, column_);
    long fast{};
    if (tryParseFull(data, result_.getLength(row_, column_), fast))
    {
        return fast;
    }
    const long long parsed = std::strtoll(data, nullptr, 10);
    if (parsed > static_cast<long long>((std::numeric_limits<long>::max)()))
    {
        return (std::numeric_limits<long>::max)();
    }
    if (parsed < static_cast<long long>((std::numeric_limits<long>::min)()))
    {
        return (std::numeric_limits<long>::min)();
    }
    return static_cast<long>(parsed);
}

template <>
inline int8_t Field::as<int8_t>() const
{
    if (isNull())
        return 0;
    const auto *data = result_.getValue(row_, column_);
    int8_t fast{};
    if (tryParseFull(data, result_.getLength(row_, column_), fast))
    {
        return fast;
    }
    if (data == nullptr)
        return 0;
    // Clamp instead of silently truncating like atoi() did.
    const long long parsed = std::strtoll(data, nullptr, 10);
    if (parsed > (std::numeric_limits<int8_t>::max)())
        return (std::numeric_limits<int8_t>::max)();
    if (parsed < (std::numeric_limits<int8_t>::min)())
        return (std::numeric_limits<int8_t>::min)();
    return static_cast<int8_t>(parsed);
}

template <>
inline long long Field::as<long long>() const
{
    if (isNull())
        return 0;
    const auto *data = result_.getValue(row_, column_);
    long long fast{};
    if (tryParseFull(data, result_.getLength(row_, column_), fast))
    {
        return fast;
    }
    if (data == nullptr)
        return 0;
    // strtoll saturates on overflow (unlike atoll, whose overflow behavior
    // is unspecified).
    return std::strtoll(data, nullptr, 10);
}

// as<unsigned int> intentionally has no specialization: the generic template
// clamps out-of-range values instead of throwing std::out_of_range (see the
// note at as<int> above).

template <>
inline unsigned long Field::as<unsigned long>() const
{
    if (isNull())
        return 0;
    const auto *data = result_.getValue(row_, column_);
    unsigned long fast{};
    if (tryParseFull(data, result_.getLength(row_, column_), fast))
    {
        return fast;
    }
    const unsigned long long parsed = std::strtoull(data, nullptr, 10);
    if (parsed >
        static_cast<unsigned long long>(
            (std::numeric_limits<unsigned long>::max)()))
    {
        return (std::numeric_limits<unsigned long>::max)();
    }
    return static_cast<unsigned long>(parsed);
}

template <>
inline uint8_t Field::as<uint8_t>() const
{
    if (isNull())
        return 0;
    const auto *data = result_.getValue(row_, column_);
    uint8_t fast{};
    if (tryParseFull(data, result_.getLength(row_, column_), fast))
    {
        return fast;
    }
    if (data == nullptr)
        return 0;
    // Clamp instead of silently truncating like atoi() did.
    const unsigned long long parsed = std::strtoull(data, nullptr, 10);
    if (parsed > (std::numeric_limits<uint8_t>::max)())
        return (std::numeric_limits<uint8_t>::max)();
    return static_cast<uint8_t>(parsed);
}

template <>
inline unsigned long long Field::as<unsigned long long>() const
{
    if (isNull())
        return 0;
    const auto *data = result_.getValue(row_, column_);
    unsigned long long fast{};
    if (tryParseFull(data, result_.getLength(row_, column_), fast))
    {
        return fast;
    }
    return std::strtoull(data, nullptr, 10);
}
}
}
