#pragma once
#include <string>
#include <sstream>
#include <string_view>
#include <charconv>
#include <type_traits>

namespace drogon
{
namespace internal
{
template <typename T, typename = void>
struct CanConvertToString : std::false_type
{
};

template <typename T>
struct CanConvertToString<
    T,
    std::void_t<decltype(std::to_string(std::declval<T>()))>> : std::true_type
{
};

#if defined(__cpp_lib_to_chars) && (__cpp_lib_to_chars >= 201611L)
template <typename T>
inline constexpr bool kOStringHasFloatingToChars =
    requires(char *first, char *last, T value) {
        std::to_chars(first,
                      last,
                      value,
                      std::chars_format::general,
                      6);
    };
#else
template <typename T>
inline constexpr bool kOStringHasFloatingToChars = false;
#endif
}

class OStringStream
{
  public:
    OStringStream() = default;

    void reserve(size_t size)
    {
        buffer_.reserve(size);
    }

    // Character overloads: the generic integral template below would print
    // a char as its numeric code (e.g. 'x' -> "120"); stream semantics
    // expect the character itself. These non-template overloads are
    // preferred over the template for exact char arguments.
    OStringStream &operator<<(char c)
    {
        buffer_.push_back(c);
        return *this;
    }
    OStringStream &operator<<(signed char c)
    {
        buffer_.push_back(static_cast<char>(c));
        return *this;
    }
    OStringStream &operator<<(unsigned char c)
    {
        buffer_.push_back(static_cast<char>(c));
        return *this;
    }

    template <typename T>
    OStringStream &operator<<(T &&value)
    {
        using Decayed = std::decay_t<T>;
        if constexpr (std::is_same_v<Decayed, bool> ||
                      std::is_integral_v<Decayed>)
        {
            appendInteger(value);
            return *this;
        }
        else if constexpr (std::is_same_v<Decayed, double> ||
                           std::is_same_v<Decayed, float>)
        {
            appendFloating(value);
            return *this;
        }
        else if constexpr (internal::CanConvertToString<T>::value)
        {
            buffer_.append(std::to_string(std::forward<T>(value)));
            return *this;
        }
        else
        {
            std::stringstream ss;
            ss << std::forward<T>(value);
            buffer_.append(ss.str());
            return *this;
        }
    }

    template <int N>
    OStringStream &operator<<(const char (&buf)[N])
    {
        buffer_.append(buf, N - 1);
        return *this;
    }

    OStringStream &operator<<(const std::string_view &str)
    {
        buffer_.append(str.data(), str.length());
        return *this;
    }

    OStringStream &operator<<(std::string_view &&str)
    {
        buffer_.append(str.data(), str.length());
        return *this;
    }

    OStringStream &operator<<(const std::string &str)
    {
        buffer_.append(str);
        return *this;
    }

    OStringStream &operator<<(std::string &&str)
    {
        buffer_.append(str);
        return *this;
    }

    OStringStream &operator<<(const double &d)
    {
        appendFloating(d);
        return *this;
    }

    OStringStream &operator<<(const float &f)
    {
        appendFloating(f);
        return *this;
    }

    OStringStream &operator<<(double &&d)
    {
        appendFloating(d);
        return *this;
    }

    OStringStream &operator<<(float &&f)
    {
        appendFloating(f);
        return *this;
    }

    OStringStream &operator<<(double &d)
    {
        return *this << static_cast<const double &>(d);
    }

    OStringStream &operator<<(float &f)
    {
        return *this << static_cast<const float &>(f);
    }

    std::string &str()
    {
        return buffer_;
    }

    const std::string &str() const
    {
        return buffer_;
    }

  private:
    template <typename T>
    void appendInteger(T value)
    {
        using Decayed = std::decay_t<T>;
        if constexpr (std::is_same_v<Decayed, bool>)
        {
            buffer_.push_back(value ? '1' : '0');
            return;
        }
        char buf[32];
        std::to_chars_result result;
        if constexpr (std::is_signed_v<Decayed>)
        {
            result = std::to_chars(buf,
                                   buf + sizeof(buf),
                                   static_cast<long long>(value));
            if (result.ec != std::errc{})
                buffer_.append(
                    std::to_string(static_cast<long long>(value)));
            else
                buffer_.append(buf, static_cast<size_t>(result.ptr - buf));
        }
        else
        {
            result = std::to_chars(buf,
                                   buf + sizeof(buf),
                                   static_cast<unsigned long long>(value));
            if (result.ec != std::errc{})
                buffer_.append(std::to_string(
                    static_cast<unsigned long long>(value)));
            else
                buffer_.append(buf, static_cast<size_t>(result.ptr - buf));
        }
    }

    template <typename T>
    void appendFloating(T value)
    {
        using Decayed = std::decay_t<T>;
        if constexpr (internal::kOStringHasFloatingToChars<Decayed>)
        {
            char buf[64];
            const auto result =
                std::to_chars(buf,
                              buf + sizeof(buf),
                              value,
                              std::chars_format::general,
                              6);
            if (result.ec == std::errc{})
            {
                buffer_.append(buf,
                                 static_cast<size_t>(result.ptr - buf));
                return;
            }
        }
        std::stringstream ss;
        ss << value;
        buffer_.append(ss.str());
    }

    std::string buffer_;
};
}
