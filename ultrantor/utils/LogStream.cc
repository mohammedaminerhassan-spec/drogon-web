#include <ultrantor/utils/LogStream.h>
#include <algorithm>
#include <limits>
#include <assert.h>
#include <string.h>
#include <stdint.h>
#include <stdio.h>
#include <iostream>

using namespace ultrantor;
using namespace ultrantor::detail;

namespace ultrantor
{
namespace detail
{
const char digits[] = "9876543210123456789";
const char *zero = digits + 9;

const char digitsHex[] = "0123456789ABCDEF";
template <typename T>
size_t convert(char buf[], T value)
{
    T i = value;
    char *p = buf;

    do
    {
        int lsd = static_cast<int>(i % 10);
        i /= 10;
        *p++ = zero[lsd];
    } while (i != 0);

    if (value < 0)
    {
        *p++ = '-';
    }
    *p = '\0';
    std::reverse(buf, p);

    return p - buf;
}

size_t convertHex(char buf[], uintptr_t value)
{
    uintptr_t i = value;
    char *p = buf;

    do
    {
        int lsd = static_cast<int>(i % 16);
        i /= 16;
        *p++ = digitsHex[lsd];
    } while (i != 0);

    *p = '\0';
    std::reverse(buf, p);

    return p - buf;
}

template class FixedBuffer<kSmallBuffer>;
template class FixedBuffer<kLargeBuffer>;

}
}

template <int SIZE>
const char *FixedBuffer<SIZE>::debugString()
{
    *cur_ = '\0';
    return data_;
}

template <int SIZE>
void FixedBuffer<SIZE>::cookieStart()
{
}

template <int SIZE>
void FixedBuffer<SIZE>::cookieEnd()
{
}

template <typename T>
void LogStream::formatInteger(T v)
{
    constexpr static int kMaxNumericSize = std::numeric_limits<T>::digits10 + 4;
    if (exBuffer_.empty() && buffer_.avail() >= kMaxNumericSize)
    {
        size_t len = convert(buffer_.current(), v);
        buffer_.add(len);
        return;
    }
    char tmp[32];
    size_t len = convert(tmp, v);
    append(tmp, len);
}

LogStream &LogStream::operator<<(short v)
{
    *this << static_cast<int>(v);
    return *this;
}

LogStream &LogStream::operator<<(unsigned short v)
{
    *this << static_cast<unsigned int>(v);
    return *this;
}

LogStream &LogStream::operator<<(int v)
{
    formatInteger(v);
    return *this;
}

LogStream &LogStream::operator<<(unsigned int v)
{
    formatInteger(v);
    return *this;
}

LogStream &LogStream::operator<<(long v)
{
    formatInteger(v);
    return *this;
}

LogStream &LogStream::operator<<(unsigned long v)
{
    formatInteger(v);
    return *this;
}

LogStream &LogStream::operator<<(const long long &v)
{
    formatInteger(v);
    return *this;
}

LogStream &LogStream::operator<<(const unsigned long long &v)
{
    formatInteger(v);
    return *this;
}

LogStream &LogStream::operator<<(const void *p)
{
    uintptr_t v = reinterpret_cast<uintptr_t>(p);
    constexpr static int kMaxNumericSize =
        std::numeric_limits<uintptr_t>::digits / 4 + 4;
    if (exBuffer_.empty() && buffer_.avail() >= kMaxNumericSize)
    {
        char *buf = buffer_.current();
        buf[0] = '0';
        buf[1] = 'x';
        size_t len = convertHex(buf + 2, v);
        buffer_.add(len + 2);
        return *this;
    }
    char tmp[24];
    tmp[0] = '0';
    tmp[1] = 'x';
    size_t len = convertHex(tmp + 2, v);
    append(tmp, len + 2);
    return *this;
}
LogStream &LogStream::operator<<(const double &v)
{
    constexpr static int kMaxNumericSize = 32;
    if (exBuffer_.empty() && buffer_.avail() >= kMaxNumericSize)
    {
        int len = snprintf(buffer_.current(), kMaxNumericSize, "%.12g", v);
        buffer_.add(len);
        return *this;
    }
    char tmp[kMaxNumericSize];
    int len = snprintf(tmp, sizeof(tmp), "%.12g", v);
    if (len > 0)
    {
        append(tmp, static_cast<size_t>(len) < sizeof(tmp)
                        ? static_cast<size_t>(len)
                        : sizeof(tmp) - 1);
    }
    return *this;
}

LogStream &LogStream::operator<<(const long double &v)
{
    constexpr static int kMaxNumericSize = 48;
    if (exBuffer_.empty() && buffer_.avail() >= kMaxNumericSize)
    {
        int len = snprintf(buffer_.current(), kMaxNumericSize, "%.12Lg", v);
        buffer_.add(len);
        return *this;
    }
    char tmp[kMaxNumericSize];
    int len = snprintf(tmp, sizeof(tmp), "%.12Lg", v);
    if (len > 0)
    {
        append(tmp, static_cast<size_t>(len) < sizeof(tmp)
                        ? static_cast<size_t>(len)
                        : sizeof(tmp) - 1);
    }
    return *this;
}

template <typename T>
Fmt::Fmt(const char *fmt, T val)
{
    const int written = snprintf(buf_, sizeof buf_, fmt, val);
    // snprintf returns the would-be length; an over-wide conversion
    // (for example a width in the format string) must not make
    // length_ exceed the buffer -- callers append length_ bytes.
    if (written <= 0)
        length_ = 0;
    else if (static_cast<size_t>(written) >= sizeof buf_)
        length_ = static_cast<int>(sizeof buf_ - 1);
    else
        length_ = written;
}
template ULTRANTOR_EXPORT Fmt::Fmt(const char *fmt, char);

template ULTRANTOR_EXPORT Fmt::Fmt(const char *fmt, short);
template ULTRANTOR_EXPORT Fmt::Fmt(const char *fmt, unsigned short);
template ULTRANTOR_EXPORT Fmt::Fmt(const char *fmt, int);
template ULTRANTOR_EXPORT Fmt::Fmt(const char *fmt, unsigned int);
template ULTRANTOR_EXPORT Fmt::Fmt(const char *fmt, long);
template ULTRANTOR_EXPORT Fmt::Fmt(const char *fmt, unsigned long);
template ULTRANTOR_EXPORT Fmt::Fmt(const char *fmt, long long);
template ULTRANTOR_EXPORT Fmt::Fmt(const char *fmt, unsigned long long);

template ULTRANTOR_EXPORT Fmt::Fmt(const char *fmt, float);
template ULTRANTOR_EXPORT Fmt::Fmt(const char *fmt, double);
