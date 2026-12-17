#include <ultrantor/utils/MsgBuffer.h>
#include <ultrantor/utils/Funcs.h>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string.h>
#ifdef _WIN32
#include <winsock2.h>
#else
#include <sys/uio.h>
#include <netinet/in.h>
#endif
#include <errno.h>
#include <assert.h>

using namespace ultrantor;
namespace ultrantor
{
static constexpr size_t kBufferOffset{8};
static constexpr size_t kShrinkMinBufferSize{64 * 1024};
}

MsgBuffer::MsgBuffer(size_t len)
    : head_(kBufferOffset), tail_(head_), bufferData_(nullptr), capacity_(0),
      initCap_(len)
{
}

MsgBuffer::~MsgBuffer()
{
    SlabAllocator::deallocate(bufferData_, capacity_);
}

MsgBuffer::MsgBuffer(const MsgBuffer &other)
    : head_(other.head_), tail_(other.tail_), bufferData_(nullptr),
      capacity_(other.capacity_), initCap_(other.initCap_)
{
    if (capacity_ > 0)
    {
        bufferData_ = static_cast<char *>(SlabAllocator::allocate(capacity_));
        const size_t readable = other.readableBytes();
        if (readable > 0)
        {
            std::memcpy(bufferData_ + head_, other.peek(), readable);
        }
    }
}

MsgBuffer &MsgBuffer::operator=(const MsgBuffer &other)
{
    if (this == &other)
        return *this;
    char *fresh = nullptr;
    if (other.capacity_ > 0)
    {
        fresh = static_cast<char *>(SlabAllocator::allocate(other.capacity_));
        const size_t readable = other.readableBytes();
        if (readable > 0)
        {
            std::memcpy(fresh + other.head_, other.peek(), readable);
        }
    }
    SlabAllocator::deallocate(bufferData_, capacity_);
    bufferData_ = fresh;
    capacity_ = other.capacity_;
    head_ = other.head_;
    tail_ = other.tail_;
    initCap_ = other.initCap_;
    return *this;
}

MsgBuffer::MsgBuffer(MsgBuffer &&other) noexcept
    : head_(other.head_), tail_(other.tail_), bufferData_(other.bufferData_),
      capacity_(other.capacity_), initCap_(other.initCap_)
{
    other.bufferData_ = nullptr;
    other.capacity_ = 0;
    other.head_ = other.tail_ = kBufferOffset;
}

MsgBuffer &MsgBuffer::operator=(MsgBuffer &&other) noexcept
{
    if (this == &other)
        return *this;
    SlabAllocator::deallocate(bufferData_, capacity_);
    bufferData_ = other.bufferData_;
    capacity_ = other.capacity_;
    head_ = other.head_;
    tail_ = other.tail_;
    initCap_ = other.initCap_;
    other.bufferData_ = nullptr;
    other.capacity_ = 0;
    other.head_ = other.tail_ = kBufferOffset;
    return *this;
}

void MsgBuffer::ensureWritableBytes(size_t len)
{
    if (writableBytes() >= len)
        return;
    // Overflow guard: readable + len + kBufferOffset must not wrap
    // size_t. Without it, a wrapped sum could satisfy the compaction
    // test below (or the growth test) while the caller still memcpys
    // len bytes into a far-too-small buffer. Contract: a length that
    // cannot fit in any representable buffer is rejected with
    // std::length_error instead of corrupting memory.
    const size_t readableForGuard = readableBytes();
    if (len > (std::numeric_limits<size_t>::max)() - kBufferOffset -
               readableForGuard)
    {
        throw std::length_error("MsgBuffer: requested length overflows buffer size");
    }
    if (head_ + writableBytes() >= (len + kBufferOffset))
    {
        if (readableBytes() > 0)
        {
            std::memmove(begin() + kBufferOffset, begin() + head_,
                         readableBytes());
        }
        tail_ = kBufferOffset + readableBytes();
        head_ = kBufferOffset;
        return;
    }
    const size_t readable = readableBytes();
    const size_t needed = readable + len + kBufferOffset;
    size_t newSize = capacity_ + capacity_ / 2;
    if (newSize < needed || newSize < capacity_)
        newSize = needed;
    char *fresh = static_cast<char *>(SlabAllocator::allocate(newSize));
    if (readable > 0)
    {
        std::memcpy(fresh + kBufferOffset, begin() + head_, readable);
    }
    SlabAllocator::deallocate(bufferData_, capacity_);
    bufferData_ = fresh;
    capacity_ = newSize;
    head_ = kBufferOffset;
    tail_ = kBufferOffset + readable;
}
void MsgBuffer::swap(MsgBuffer &buf) noexcept
{
    std::swap(bufferData_, buf.bufferData_);
    std::swap(capacity_, buf.capacity_);
    std::swap(head_, buf.head_);
    std::swap(tail_, buf.tail_);
    std::swap(initCap_, buf.initCap_);
}
void MsgBuffer::append(const MsgBuffer &buf)
{
    const size_t len = buf.readableBytes();
    if (len == 0)
        return;
    ensureWritableBytes(len);
    std::memcpy(bufferData_ + tail_, buf.peek(), len);
    tail_ += len;
}
void MsgBuffer::append(const char *buf, size_t len)
{
    if (len == 0)
        return;
    ensureWritableBytes(len);
    std::memcpy(bufferData_ + tail_, buf, len);
    tail_ += len;
}
#ifndef _WIN32
void MsgBuffer::append(const struct iovec *iov, size_t iovcnt)
{
    size_t total = 0;
    for (size_t i = 0; i < iovcnt; ++i)
    {
        assert(iov[i].iov_len == 0 || iov[i].iov_base != nullptr);
        total += iov[i].iov_len;
        assert(total >= iov[i].iov_len);
    }
    if (total == 0)
        return;
    ensureWritableBytes(total);
    for (size_t i = 0; i < iovcnt; ++i)
    {
        if (iov[i].iov_len == 0)
            continue;
        std::memcpy(bufferData_ + tail_, iov[i].iov_base, iov[i].iov_len);
        tail_ += iov[i].iov_len;
    }
}
#endif
void MsgBuffer::appendInt16(const uint16_t s)
{
    uint16_t ss = htons(s);
    append(static_cast<const char *>((void *)&ss), 2);
}
void MsgBuffer::appendInt32(const uint32_t i)
{
    uint32_t ii = htonl(i);
    append(static_cast<const char *>((void *)&ii), 4);
}
void MsgBuffer::appendInt64(const uint64_t l)
{
    uint64_t ll = hton64(l);
    append(static_cast<const char *>((void *)&ll), 8);
}

void MsgBuffer::addInFrontInt16(const uint16_t s)
{
    uint16_t ss = htons(s);
    addInFront(static_cast<const char *>((void *)&ss), 2);
}
void MsgBuffer::addInFrontInt32(const uint32_t i)
{
    uint32_t ii = htonl(i);
    addInFront(static_cast<const char *>((void *)&ii), 4);
}
void MsgBuffer::addInFrontInt64(const uint64_t l)
{
    uint64_t ll = hton64(l);
    addInFront(static_cast<const char *>((void *)&ll), 8);
}

uint16_t MsgBuffer::peekInt16() const
{
    assert(readableBytes() >= 2);
    uint16_t rs;
    std::memcpy(&rs, peek(), sizeof(rs));
    return ntohs(rs);
}
uint32_t MsgBuffer::peekInt32() const
{
    assert(readableBytes() >= 4);
    uint32_t rl;
    std::memcpy(&rl, peek(), sizeof(rl));
    return ntohl(rl);
}
uint64_t MsgBuffer::peekInt64() const
{
    assert(readableBytes() >= 8);
    uint64_t rll;
    std::memcpy(&rll, peek(), sizeof(rll));
    return ntoh64(rll);
}

void MsgBuffer::retrieve(size_t len)
{
    if (len >= readableBytes())
    {
        retrieveAll();
        return;
    }
    head_ += len;
}
void MsgBuffer::retrieveAll()
{
    const size_t shrinkThreshold =
        initCap_ > ((std::numeric_limits<size_t>::max)() / 4)
            ? (std::numeric_limits<size_t>::max)()
            : std::max(initCap_ * 4, kShrinkMinBufferSize);
    if (capacity_ > shrinkThreshold)
    {
        const size_t smallerCap = initCap_ + kBufferOffset;
        char *smaller =
            static_cast<char *>(SlabAllocator::allocate(smallerCap));
        SlabAllocator::deallocate(bufferData_, capacity_);
        bufferData_ = smaller;
        capacity_ = smallerCap;
    }
    tail_ = head_ = kBufferOffset;
}
ssize_t MsgBuffer::readFd(int fd, int *retErrno)
{
    if (capacity_ == 0 && initCap_ > 0)
    {
        ensureWritableBytes(initCap_);
    }
#ifdef _WIN32
    size_t writable = writableBytes();
    if (writable == 0)
    {
        ensureWritableBytes(8192);
        writable = writableBytes();
    }
    int n = ::recv(fd, begin() + tail_, static_cast<int>(writable), 0);
    if (n < 0)
    {
        *retErrno = WSAGetLastError();
    }
    else
    {
        tail_ += static_cast<size_t>(n);
    }
    return n;
#else
    char extBuffer[8192];
    struct iovec vec[2];
    size_t writable = writableBytes();
    vec[0].iov_base = bufferData_ != nullptr ? begin() + tail_ : nullptr;
    vec[0].iov_len = static_cast<int>(writable);
    vec[1].iov_base = extBuffer;
    vec[1].iov_len = sizeof(extBuffer);
    const int iovcnt = (writable < sizeof extBuffer) ? 2 : 1;
    ssize_t n = ::readv(fd, vec, iovcnt);
    if (n < 0)
    {
        *retErrno = errno;
    }
    else if (static_cast<size_t>(n) <= writable)
    {
        tail_ += n;
    }
    else
    {
        tail_ += writable;
        append(extBuffer, n - writable);
    }
    return n;
#endif
}

std::string MsgBuffer::read(size_t len)
{
    if (len > readableBytes())
        len = readableBytes();
    std::string ret;
    // peek() is nullptr on a never-allocated (empty) buffer, and
    // constructing std::string from (nullptr, 0) is undefined
    // behavior; only build the string when there is something to read.
    // len > 0 implies readableBytes() > 0, hence a live buffer.
    if (len > 0)
    {
        ret.assign(peek(), len);
    }
    retrieve(len);
    return ret;
}
uint8_t MsgBuffer::readInt8()
{
    uint8_t ret = peekInt8();
    retrieve(1);
    return ret;
}
uint16_t MsgBuffer::readInt16()
{
    uint16_t ret = peekInt16();
    retrieve(2);
    return ret;
}
uint32_t MsgBuffer::readInt32()
{
    uint32_t ret = peekInt32();
    retrieve(4);
    return ret;
}
uint64_t MsgBuffer::readInt64()
{
    uint64_t ret = peekInt64();
    retrieve(8);
    return ret;
}

void MsgBuffer::addInFront(const char *buf, size_t len)
{
    // Nothing to prepend; also avoids nullptr arithmetic on a
    // never-allocated buffer (begin() + head_ - len with
    // bufferData_ == nullptr would be UB even with len == 0, and
    // memcpy from a null buf is UB regardless of length).
    if (len == 0)
        return;
    if (bufferData_ != nullptr && head_ >= len)
    {
        memcpy(begin() + head_ - len, buf, len);
        head_ -= len;
        return;
    }
    if (len <= writableBytes())
    {
        if (readableBytes() > 0)
        {
            std::memmove(begin() + head_ + len, begin() + head_,
                         readableBytes());
        }
        memcpy(begin() + head_, buf, len);
        tail_ += len;
        return;
    }
    MsgBuffer newBuf;
    newBuf.ensureWritableBytes(len + readableBytes());
    newBuf.append(buf, len);
    newBuf.append(*this);
    swap(newBuf);
}
