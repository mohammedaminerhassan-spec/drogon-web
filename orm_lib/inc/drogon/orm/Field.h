#pragma once

#include <drogon/exports.h>
#include <string_view>
#include <drogon/orm/ArrayParser.h>
#include <drogon/orm/Result.h>
#include <drogon/orm/Row.h>
#include <trantor/utils/Logger.h>
#include <cstdlib>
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
        return parseNumeric<T>(data_);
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
                    std::make_shared<T>(parseNumeric<T>(arrVal.second.c_str())));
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
    static T parseNumeric(const char *data)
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
            return static_cast<T>(std::strtod(data, nullptr));
        }
        else
        {
            T value = T();
            try
            {
                std::stringstream ss(data);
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
    return std::stof(result_.getValue(row_, column_));
}

template <>
inline double Field::as<double>() const
{
    if (isNull())
        return 0.0;
    return std::stod(result_.getValue(row_, column_));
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

template <>
inline int Field::as<int>() const
{
    if (isNull())
        return 0;
    return std::stoi(result_.getValue(row_, column_));
}

template <>
inline long Field::as<long>() const
{
    if (isNull())
        return 0;
    return std::stol(result_.getValue(row_, column_));
}

template <>
inline int8_t Field::as<int8_t>() const
{
    if (isNull())
        return 0;
    return static_cast<int8_t>(atoi(result_.getValue(row_, column_)));
}

template <>
inline long long Field::as<long long>() const
{
    if (isNull())
        return 0;
    return atoll(result_.getValue(row_, column_));
}

template <>
inline unsigned int Field::as<unsigned int>() const
{
    if (isNull())
        return 0;
    return static_cast<unsigned int>(
        std::stoul(result_.getValue(row_, column_)));
}

template <>
inline unsigned long Field::as<unsigned long>() const
{
    if (isNull())
        return 0;
    return std::stoul(result_.getValue(row_, column_));
}

template <>
inline uint8_t Field::as<uint8_t>() const
{
    if (isNull())
        return 0;
    return static_cast<uint8_t>(atoi(result_.getValue(row_, column_)));
}

template <>
inline unsigned long long Field::as<unsigned long long>() const
{
    if (isNull())
        return 0;
    return std::stoull(result_.getValue(row_, column_));
}
}
}
