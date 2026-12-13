#include <trantor/utils/MsgBuffer.h>
#include <trantor/utils/Funcs.h>
#include <cstring>
#include <limits>
#include <string.h>
#include <sys/uio.h>
#include <netinet/in.h>
#include <errno.h>
#include <assert.h>

using namespace trantor;
namespace trantor
{
static constexpr size_t kBufferOffset{8};
static constexpr size_t kShrinkMinBufferSize{64 * 1024};
}

MsgBuffer::MsgBuffer(size_t len)
    : head_(kBufferOffset), initCap_(len), tail_(head_)
{
    // Lazy allocation: no storage until first append/readFd.
    // initCap_ only sizes the first growth step. At C10M idle
    // connection counts this keeps per-connection buffer RAM at
    // zero for connections that never (or no longer) carry data.
}

void MsgBuffer::ensureWritableBytes(size_t len)
{
    if (writableBytes() >= len)
        return;
    if (head_ + writableBytes() >=
        (len + kBufferOffset))
    {
        std::copy(begin() + head_, begin() + tail_, begin() + kBufferOffset);
        tail_ = kBufferOffset + (tail_ - head_);
        head_ = kBufferOffset;
        return;
    }
    const size_t readable = readableBytes();
    size_t newSize = buffer_.size() * 2;
    if (newSize < readable + len + kBufferOffset)
        newSize = readable + len + kBufferOffset;
    std::vector<char> fresh(newSize);
    if (readable > 0)
    {
        std::memcpy(fresh.data() + kBufferOffset, begin() + head_, readable);
    }
    buffer_.swap(fresh);
    head_ = kBufferOffset;
    tail_ = kBufferOffset + readable;
}
void MsgBuffer::swap(MsgBuffer &buf) noexcept
{
    buffer_.swap(buf.buffer_);
    std::swap(head_, buf.head_);
    std::swap(tail_, buf.tail_);
}
void MsgBuffer::append(const MsgBuffer &buf)
{
    if (buf.readableBytes() == 0)
        return;
    ensureWritableBytes(buf.readableBytes());
    memcpy(&buffer_[tail_], buf.peek(), buf.readableBytes());
    tail_ += buf.readableBytes();
}
void MsgBuffer::append(const char *buf, size_t len)
{
    if (len == 0)
        return;
    ensureWritableBytes(len);
    memcpy(&buffer_[tail_], buf, len);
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
        memcpy(&buffer_[tail_], iov[i].iov_base, iov[i].iov_len);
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
        initCap_ > ((std::numeric_limits<size_t>::max)() / 8)
            ? (std::numeric_limits<size_t>::max)()
            : std::max(initCap_ * 8, kShrinkMinBufferSize);
    if (buffer_.size() > shrinkThreshold)
    {
        std::vector<char> smaller(initCap_ + kBufferOffset);
        buffer_.swap(smaller);
    }
    tail_ = head_ = kBufferOffset;
}
ssize_t MsgBuffer::readFd(int fd, int *retErrno)
{
    char extBuffer[8192];
    struct iovec vec[2];
    size_t writable = writableBytes();
    vec[0].iov_base = begin() + tail_;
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
        // tail_ + writable == buffer_.size() for an allocated
        // buffer; for the lazy empty state writable is 0 and
        // tail_ must stay at head_ (8) so append() below sees a
        // valid readableBytes() instead of an underflow.
        tail_ += writable;
        append(extBuffer, n - writable);
    }
    return n;
}

std::string MsgBuffer::read(size_t len)
{
    if (len > readableBytes())
        len = readableBytes();
    std::string ret(peek(), len);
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
    // The in-place branches require allocated storage; a lazy
    // empty buffer has head_ == 8 with no allocation behind it
    // and must take the growing path below.
    if (!buffer_.empty() && head_ >= len)
    {
        memcpy(begin() + head_ - len, buf, len);
        head_ -= len;
        return;
    }
    if (len <= writableBytes())
    {
        std::copy(begin() + head_, begin() + tail_, begin() + head_ + len);
        memcpy(begin() + head_, buf, len);
        tail_ += len;
        return;
    }
    size_t newLen;
    if (len + readableBytes() < initCap_)
        newLen = initCap_;
    else
        newLen = len + readableBytes();
    MsgBuffer newBuf(newLen);
    newBuf.append(buf, len);
    newBuf.append(*this);
    swap(newBuf);
}
