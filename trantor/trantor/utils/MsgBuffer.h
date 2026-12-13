#pragma once
#include <trantor/utils/NonCopyable.h>
#include <trantor/exports.h>
#include <vector>
#include <string>
#include <string_view>
#include <algorithm>
#include <stdio.h>
#include <assert.h>
#include <string.h>
#include <cstdint>
#ifndef _WIN32
#include <sys/uio.h>
#endif
#if defined(_WIN32) && !defined(_SSIZE_T_DEFINED)
using ssize_t = std::intptr_t;
#endif

#define TRANTOR_BUFFER_DEFAULT_LENGTH 2048

namespace trantor
{
class TRANTOR_EXPORT MsgBuffer
{
  public:
    explicit MsgBuffer(size_t len = TRANTOR_BUFFER_DEFAULT_LENGTH);
    const char *peek() const
    {
        return buffer_.empty() ? nullptr : begin() + head_;
    }
    const char *beginWrite() const
    {
        return buffer_.empty() ? nullptr : begin() + tail_;
    }
    char *beginWrite()
    {
        return buffer_.empty() ? nullptr : begin() + tail_;
    }
    uint8_t peekInt8() const
    {
        assert(readableBytes() >= 1);
        return *(static_cast<const uint8_t *>((void *)peek()));
    }
    uint16_t peekInt16() const;
    uint32_t peekInt32() const;
    uint64_t peekInt64() const;
    std::string read(size_t len);
    uint8_t readInt8();
    uint16_t readInt16();
    uint32_t readInt32();
    uint64_t readInt64();
    void swap(MsgBuffer &buf) noexcept;
    size_t readableBytes() const
    {
        return tail_ - head_;
    }
    size_t writableBytes() const
    {
        // Lazy allocation: buffer_ may be empty (tail_ == head_ ==
        // initial offset) until the first append/read.
        return buffer_.size() > tail_ ? buffer_.size() - tail_ : 0;
    }
    // Releases all storage (back to the lazy empty state). Callers
    // must have consumed all readable bytes first; used to drop the
    // per-connection buffer footprint of idle connections to zero.
    void releaseAll()
    {
        std::vector<char> empty;
        buffer_.swap(empty);
        head_ = tail_ = 8;
    }
    void append(const MsgBuffer &buf);
    template <int N>
    void append(const char (&buf)[N])
    {
        assert(strnlen(buf, N) == N - 1);
        append(buf, N - 1);
    }
    void append(const char *buf, size_t len);
#ifndef _WIN32
    // Scatter-gather append: copies every segment in order.
    // iov must point to iovcnt valid segments; each iov_base
    // must be non-null when its iov_len is greater than zero.
    void append(const struct iovec *iov, size_t iovcnt);
    // The readable region as a single iovec, ready to hand to
    // writev() without copying.  Valid until the next mutation.
    struct iovec readableIov() const
    {
        struct iovec iov;
        iov.iov_base = const_cast<char *>(peek());
        iov.iov_len = readableBytes();
        return iov;
    }
#endif
    void append(const std::string &buf)
    {
        append(buf.c_str(), buf.length());
    }
    void append(std::string_view buf)
    {
        append(buf.data(), buf.size());
    }
    void appendInt8(const uint8_t b)
    {
        append(static_cast<const char *>((void *)&b), 1);
    }
    void appendInt16(const uint16_t s);
    void appendInt32(const uint32_t i);
    void appendInt64(const uint64_t l);
    void addInFront(const char *buf, size_t len);
    void addInFrontInt8(const uint8_t b)
    {
        addInFront(static_cast<const char *>((void *)&b), 1);
    }
    void addInFrontInt16(const uint16_t s);
    void addInFrontInt32(const uint32_t i);
    void addInFrontInt64(const uint64_t l);
    void retrieveAll();
    void retrieve(size_t len);
    ssize_t readFd(int fd, int *retErrno);
    void retrieveUntil(const char *end)
    {
        assert(peek() <= end);
        assert(end <= beginWrite());
        retrieve(end - peek());
    }
    const char *findCRLF() const
    {
        const char *p = peek();
        const char *end = beginWrite();
        while (p < end)
        {
            p = static_cast<const char *>(memchr(p, '\r', end - p));
            if (p == nullptr || p + 1 >= end)
                return nullptr;
            if (p[1] == '\n')
                return p;
            ++p;
        }
        return nullptr;
    }
    void ensureWritableBytes(size_t len);
    void hasWritten(size_t len)
    {
        assert(len <= writableBytes());
        tail_ += len;
    }
    void unwrite(size_t offset)
    {
        assert(readableBytes() >= offset);
        tail_ -= offset;
    }
    const char &operator[](size_t offset) const
    {
        assert(readableBytes() >= offset);
        return peek()[offset];
    }
    char &operator[](size_t offset)
    {
        assert(readableBytes() >= offset);
        return begin()[head_ + offset];
    }

  private:
    size_t head_;
    size_t initCap_;
    std::vector<char> buffer_;
    size_t tail_;
    const char *begin() const
    {
        return buffer_.data();
    }
    char *begin()
    {
        return buffer_.data();
    }
};

inline void swap(MsgBuffer &one, MsgBuffer &two) noexcept
{
    one.swap(two);
}
}

namespace std
{
template <>
inline void swap(trantor::MsgBuffer &one, trantor::MsgBuffer &two) noexcept
{
    one.swap(two);
}
}
