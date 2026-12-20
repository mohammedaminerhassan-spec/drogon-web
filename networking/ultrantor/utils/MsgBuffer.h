#pragma once
#include <ultrantor/utils/NonCopyable.h>
#include <ultrantor/utils/SlabAllocator.h>
#include <ultrantor/exports.h>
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

#define ULTRANTOR_BUFFER_DEFAULT_LENGTH 2048

namespace ultrantor
{
class ULTRANTOR_EXPORT MsgBuffer
{
  public:
    explicit MsgBuffer(size_t len = ULTRANTOR_BUFFER_DEFAULT_LENGTH);
    ~MsgBuffer();
    MsgBuffer(const MsgBuffer &other);
    MsgBuffer &operator=(const MsgBuffer &other);
    MsgBuffer(MsgBuffer &&other) noexcept;
    MsgBuffer &operator=(MsgBuffer &&other) noexcept;
    const char *peek() const
    {
        return bufferData_ == nullptr ? nullptr : begin() + head_;
    }
    const char *beginWrite() const
    {
        return bufferData_ == nullptr ? nullptr : begin() + tail_;
    }
    char *beginWrite()
    {
        return bufferData_ == nullptr ? nullptr : begin() + tail_;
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
        return capacity_ > tail_ ? capacity_ - tail_ : 0;
    }
    size_t capacityBytes() const
    {
        return capacity_;
    }
    void setAutoShrink(bool enable) noexcept
    {
        autoShrink_ = enable;
    }
    void releaseAll()
    {
        SlabAllocator::deallocate(bufferData_, capacity_);
        bufferData_ = nullptr;
        capacity_ = 0;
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
    void append(const struct iovec *iov, size_t iovcnt);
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
    size_t tail_;
    char *bufferData_;
    size_t capacity_;
    size_t initCap_;
    bool autoShrink_{true};
    const char *begin() const
    {
        return bufferData_;
    }
    char *begin()
    {
        return bufferData_;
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
inline void swap(ultrantor::MsgBuffer &one, ultrantor::MsgBuffer &two) noexcept
{
    one.swap(two);
}
}
