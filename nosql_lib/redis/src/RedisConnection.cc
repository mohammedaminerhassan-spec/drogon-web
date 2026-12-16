#include "RedisConnection.h"
#include <drogon/nosql/RedisResult.h>
#include <cstdio>
#include <cstdarg>
#include <future>
#include <new>
#include <string.h>
#include <vector>

#ifdef _MSC_VER
#define strcasecmp _stricmp
#endif

#ifdef __linux__
#include <sys/socket.h>
#endif

using namespace drogon::nosql;

namespace
{
size_t countDecimalDigits(size_t value) noexcept
{
    size_t digits = 1;
    while (value >= 10)
    {
        value /= 10;
        ++digits;
    }
    return digits;
}

size_t bulkLen(size_t len) noexcept
{
    return 1 + countDecimalDigits(len) + 2 + len + 2;
}

enum class SpecKind
{
    kString,
    kBinary,
    kPercent,
    kInt,
    kLong,
    kLongLong,
    kDouble,
    kInvalid
};

struct SpecInfo
{
    SpecKind kind;
    size_t length;
};

bool isIntConversion(char c) noexcept
{
    return c == 'd' || c == 'i' || c == 'o' || c == 'u' || c == 'x' ||
           c == 'X';
}

bool isDoubleConversion(char c) noexcept
{
    return c == 'e' || c == 'E' || c == 'f' || c == 'F' || c == 'g' ||
           c == 'G' || c == 'a' || c == 'A';
}

SpecInfo invalidSpec() noexcept
{
    return {SpecKind::kInvalid, 0};
}
SpecInfo classifySpec(const char *spec) noexcept
{
    if (spec[1] == 's')
    {
        return {SpecKind::kString, 2};
    }
    if (spec[1] == 'b')
    {
        return {SpecKind::kBinary, 2};
    }
    if (spec[1] == '%')
    {
        return {SpecKind::kPercent, 2};
    }
    const char *p = spec + 1;
    while (*p == '#' || *p == '0' || *p == '-' || *p == '+' || *p == ' ')
    {
        ++p;
    }
    while (*p >= '0' && *p <= '9')
    {
        ++p;
    }
    if (*p == '.')
    {
        ++p;
        while (*p >= '0' && *p <= '9')
        {
            ++p;
        }
    }
    if (*p == '\0')
    {
        return invalidSpec();
    }
    if (isIntConversion(*p))
    {
        return {SpecKind::kInt, static_cast<size_t>((p + 1) - spec)};
    }
    if (isDoubleConversion(*p))
    {
        return {SpecKind::kDouble, static_cast<size_t>((p + 1) - spec)};
    }
    if (p[0] == 'h' && p[1] == 'h')
    {
        p += 2;
        if (*p != '\0' && isIntConversion(*p))
        {
            return {SpecKind::kInt, static_cast<size_t>((p + 1) - spec)};
        }
        return invalidSpec();
    }
    if (p[0] == 'h')
    {
        p += 1;
        if (*p != '\0' && isIntConversion(*p))
        {
            return {SpecKind::kInt, static_cast<size_t>((p + 1) - spec)};
        }
        return invalidSpec();
    }
    if (p[0] == 'l' && p[1] == 'l')
    {
        p += 2;
        if (*p != '\0' && isIntConversion(*p))
        {
            return {SpecKind::kLongLong,
                    static_cast<size_t>((p + 1) - spec)};
        }
        return invalidSpec();
    }
    if (p[0] == 'l')
    {
        p += 1;
        if (*p != '\0' && isIntConversion(*p))
        {
            return {SpecKind::kLong, static_cast<size_t>((p + 1) - spec)};
        }
        return invalidSpec();
    }
    return invalidSpec();
}
constexpr size_t kMaxNumericSpecLen = 14;

size_t numericPieceLen(const char *spec, size_t specLen, va_list ap) noexcept
{
    if (specLen >= kMaxNumericSpecLen)
    {
        return 0;
    }
    char fmt[16];
    std::memcpy(fmt, spec, specLen);
    fmt[specLen] = '\0';
    va_list copy;
    va_copy(copy, ap);
    const int len = std::vsnprintf(nullptr, 0, fmt, copy);
    va_end(copy);
    return len > 0 ? static_cast<size_t>(len) : 0;
}

struct MeasureHandler
{
    size_t curLen{0};
    size_t count{0};
    size_t smallLens[16]{};
    std::vector<size_t> bigLens;

    void argBegin()
    {
        curLen = 0;
    }
    void bytes(const char *, size_t len)
    {
        curLen += len;
    }
    void numeric(const char *spec, size_t len, SpecKind, va_list ap)
    {
        curLen += numericPieceLen(spec, len, ap);
    }
    void argEnd()
    {
        if (count < 16)
        {
            smallLens[count] = curLen;
        }
        else
        {
            if (bigLens.empty())
            {
                bigLens.assign(smallLens, smallLens + 16);
            }
            bigLens.push_back(curLen);
        }
        ++count;
    }
    size_t argLen(size_t index) const
    {
        return index < 16 ? smallLens[index] : bigLens[index];
    }
};

struct WriteHandler
{
    char *dst;
    size_t total;
    const MeasureHandler *measure;
    size_t pos{0};
    size_t argIndex{0};

    void checkRange(size_t len) const
    {
        if (pos + len > total)
        {
            throw RedisException(RedisErrorCode::kInternalError,
                                 "command format length mismatch");
        }
    }
    void argBegin()
    {
        char hdr[32];
        const int len = std::snprintf(hdr,
                                      sizeof(hdr),
                                      "$%zu\r\n",
                                      measure->argLen(argIndex));
        if (len < 0)
        {
            throw RedisException(RedisErrorCode::kInternalError,
                                 "command format length mismatch");
        }
        checkRange(static_cast<size_t>(len));
        std::memcpy(dst + pos, hdr, static_cast<size_t>(len));
        pos += static_cast<size_t>(len);
    }
    void bytes(const char *data, size_t len)
    {
        checkRange(len);
        std::memcpy(dst + pos, data, len);
        pos += len;
    }
    void numeric(const char *spec, size_t len, SpecKind, va_list ap)
    {
        const size_t need = numericPieceLen(spec, len, ap);
        checkRange(need);
        if (need == 0)
        {
            return;
        }
        char fmt[16];
        std::memcpy(fmt, spec, len);
        fmt[len] = '\0';
        char stackBuf[64];
        std::vector<char> heapBuf;
        char *buf = stackBuf;
        size_t bufCap = sizeof(stackBuf);
        if (need + 1 > bufCap)
        {
            heapBuf.resize(need + 1);
            buf = heapBuf.data();
            bufCap = heapBuf.size();
        }
        va_list copy;
        va_copy(copy, ap);
        const int written = std::vsnprintf(buf, bufCap, fmt, copy);
        va_end(copy);
        if (written < 0)
        {
            throw RedisException(RedisErrorCode::kInternalError,
                                 "command format length mismatch");
        }
        std::memcpy(dst + pos, buf, need);
        pos += need;
    }
    void argEnd()
    {
        checkRange(2);
        dst[pos++] = '\r';
        dst[pos++] = '\n';
        ++argIndex;
    }
};

template <typename Handler>
size_t walkFormat(const char *format, va_list ap, Handler &handler)
{
    size_t argc = 0;
    bool touched = false;
    const char *c = format;
    while (*c != '\0')
    {
        if (*c != '%' || c[1] == '\0')
        {
            if (*c == ' ')
            {
                if (touched)
                {
                    handler.argEnd();
                    ++argc;
                    touched = false;
                }
            }
            else
            {
                if (!touched)
                {
                    handler.argBegin();
                }
                handler.bytes(c, 1);
                touched = true;
            }
            ++c;
            continue;
        }
        const SpecInfo spec = classifySpec(c);
        switch (spec.kind)
        {
            case SpecKind::kString:
            {
                char *arg = va_arg(ap, char *);
                if (arg == nullptr)
                {
                    throw RedisException(RedisErrorCode::kInternalError,
                                         "Invalid format string");
                }
                const size_t len = std::strlen(arg);
                if (!touched)
                {
                    handler.argBegin();
                }
                if (len > 0)
                {
                    handler.bytes(arg, len);
                }
                touched = true;
                break;
            }
            case SpecKind::kBinary:
            {
                char *arg = va_arg(ap, char *);
                const size_t len = va_arg(ap, size_t);
                if (len > 0 && arg == nullptr)
                {
                    throw RedisException(RedisErrorCode::kInternalError,
                                         "Invalid format string");
                }
                if (!touched)
                {
                    handler.argBegin();
                }
                if (len > 0)
                {
                    handler.bytes(arg, len);
                }
                touched = true;
                break;
            }
            case SpecKind::kPercent:
            {
                if (!touched)
                {
                    handler.argBegin();
                }
                handler.bytes("%", 1);
                touched = true;
                break;
            }
            case SpecKind::kInt:
            case SpecKind::kLong:
            case SpecKind::kLongLong:
            case SpecKind::kDouble:
            {
                if (!touched)
                {
                    handler.argBegin();
                }
                va_list specAp;
                va_copy(specAp, ap);
                try
                {
                    handler.numeric(c, spec.length, spec.kind, specAp);
                }
                catch (...)
                {
                    va_end(specAp);
                    throw;
                }
                va_end(specAp);
                switch (spec.kind)
                {
                    case SpecKind::kInt:
                        (void)va_arg(ap, int);
                        break;
                    case SpecKind::kLong:
                        (void)va_arg(ap, long);
                        break;
                    case SpecKind::kLongLong:
                        (void)va_arg(ap, long long);
                        break;
                    default:
                        (void)va_arg(ap, double);
                        break;
                }
                touched = true;
                break;
            }
            case SpecKind::kInvalid:
            default:
                throw RedisException(RedisErrorCode::kInternalError,
                                     "Invalid format string");
        }
        c += spec.length;
    }
    if (touched)
    {
        handler.argEnd();
        ++argc;
    }
    return argc;
}

// Iterative reply-size guard. A reply tree that exceeds these bounds is
// reported to the caller as kTooLarge instead of being handed to user code
// (which copies strings and recurses over arrays). hiredis allocates the
// reply itself before this check runs; the guard bounds everything the
// client does with the reply afterwards.
bool replyWithinLimits(const redisReply *reply)
{
    constexpr size_t kMaxReplyBytes = 512 * 1024 * 1024;
    constexpr size_t kMaxReplyElements = 4000000;
    constexpr size_t kMaxReplyDepth = 128;
    if (!reply)
    {
        return true;
    }
    // Index-based traversal: the explicit stack holds at most one frame
    // per depth level (the path from the root to the current node), never
    // all siblings of a wide array. Depth is therefore bounded by
    // kMaxReplyDepth entries regardless of reply width.
    struct Frame
    {
        const redisReply *node;
        size_t nextChild{0};
    };
    size_t totalBytes = 0;
    size_t totalNodes = 0;
    auto countReplyNode = [&](const redisReply *node) {
        if (!node)
        {
            return true;
        }
        if (++totalNodes > kMaxReplyElements)
        {
            return false;
        }
        switch (node->type)
        {
            case REDIS_REPLY_STRING:
            case REDIS_REPLY_STATUS:
            case REDIS_REPLY_ERROR:
#if defined(REDIS_REPLY_BIG_NUMBER)
            case REDIS_REPLY_BIG_NUMBER:
#endif
#if defined(REDIS_REPLY_VERBATIM_STRING)
            case REDIS_REPLY_VERBATIM_STRING:
#endif
            {
                if (node->str && node->len > 0)
                {
                    const size_t len = static_cast<size_t>(node->len);
                    if (len > kMaxReplyBytes ||
                        totalBytes > kMaxReplyBytes - len)
                    {
                        return false;
                    }
                    totalBytes += len;
                }
                return true;
            }
            default:
                return true;
        }
    };
    if (!countReplyNode(reply))
    {
        return false;
    }
    std::vector<Frame> stack;
    stack.reserve(kMaxReplyDepth + 1);
    stack.push_back(Frame{reply, 0});
    while (!stack.empty())
    {
        Frame &frame = stack.back();
        const redisReply *node = frame.node;
        bool isArray = false;
        switch (node->type)
        {
            case REDIS_REPLY_ARRAY:
#if defined(REDIS_REPLY_MAP)
            case REDIS_REPLY_MAP:
#endif
#if defined(REDIS_REPLY_SET)
            case REDIS_REPLY_SET:
#endif
#if defined(REDIS_REPLY_PUSH)
            case REDIS_REPLY_PUSH:
#endif
                isArray = true;
                break;
            default:
                break;
        }
        if (!isArray || frame.nextChild >= node->elements)
        {
            stack.pop_back();
            continue;
        }
        if (stack.size() > kMaxReplyDepth)
        {
            return false;
        }
        const redisReply *child = node->element[frame.nextChild++];
        if (!countReplyNode(child))
        {
            return false;
        }
        if (child)
        {
            stack.push_back(Frame{child, 0});
        }
    }
    return true;
}
}

void RedisConnection::formatCommandInto(std::string &out,
                                        const char *format,
                                        va_list ap)
{
    try
    {
        MeasureHandler measure;
        va_list measureAp;
        va_copy(measureAp, ap);
        size_t argc = 0;
        try
        {
            argc = walkFormat(format, measureAp, measure);
        }
        catch (...)
        {
            va_end(measureAp);
            throw;
        }
        va_end(measureAp);
        size_t totlen = 1 + countDecimalDigits(argc) + 2;
        for (size_t i = 0; i < argc; ++i)
        {
            totlen += bulkLen(measure.argLen(i));
        }
        if (totlen > RedisConnection::kMaxFormattedCommandBytes)
        {
            throw RedisException(
                RedisErrorCode::kTooLarge,
                "redis command exceeds maximum formatted size");
        }
        out.resize(totlen);
        WriteHandler writer{out.data(), totlen, &measure, 0, 0};
        const int hdrLen =
            std::snprintf(out.data(), totlen + 1, "*%zu\r\n", argc);
        if (hdrLen < 0 || static_cast<size_t>(hdrLen) > totlen)
        {
            throw RedisException(RedisErrorCode::kInternalError,
                                 "command format length mismatch");
        }
        writer.pos = static_cast<size_t>(hdrLen);
        walkFormat(format, ap, writer);
        if (writer.pos != totlen)
        {
            throw RedisException(RedisErrorCode::kInternalError,
                                 "command format length mismatch");
        }
    }
    catch (const RedisException &)
    {
        throw;
    }
    catch (const std::exception &)
    {
        throw RedisException(RedisErrorCode::kInternalError,
                             "Out of memory");
    }
}

std::string RedisConnection::getFormattedCommand(const std::string &command,
                                                 va_list ap) noexcept(false)
{
    std::string out;
    formatCommandInto(out, command.c_str(), ap);
    return out;
}

std::string RedisConnection::formatArgvCommand(
    const std::vector<std::string> &argv)
{
    size_t totlen = 1 + countDecimalDigits(argv.size()) + 2;
    for (const auto &arg : argv)
    {
        totlen += bulkLen(arg.size());
        if (totlen > kMaxFormattedCommandBytes)
        {
            throw RedisException(
                RedisErrorCode::kTooLarge,
                "redis command exceeds maximum formatted size");
        }
    }
    std::string out;
    out.reserve(totlen);
    char hdr[32];
    int len = std::snprintf(hdr, sizeof(hdr), "*%zu\r\n", argv.size());
    out.append(hdr, static_cast<size_t>(len));
    for (const auto &arg : argv)
    {
        len = std::snprintf(hdr, sizeof(hdr), "$%zu\r\n", arg.size());
        out.append(hdr, static_cast<size_t>(len));
        out.append(arg);
        out.append("\r\n", 2);
    }
    return out;
}

void RedisConnection::startConnection()
{
    auto selfPtr = shared_from_this();
    loop_->queueInLoop([this, selfPtr]() {
        (void)selfPtr;
        startConnectionInLoop();
    });
}

RedisConnection::RedisConnection(const ultrantor::InetAddress &serverAddress,
                                 const std::string &hostname,
                                 const std::string &username,
                                 const std::string &password,
                                 unsigned int db,
                                 ultrantor::EventLoop *loop)
    : serverAddr_(serverAddress),
      hostname_(hostname),
      username_(username),
      password_(password),
      db_(db),
      loop_(loop)
{
    assert(loop_);
}

void RedisConnection::startConnectionInLoop()
{
    loop_->assertInLoopThread();
    assert(!redisContext_);

    if (!resolver_)
        resolver_ = ultrantor::Resolver::newResolver(loop_);

    auto thisPtr = shared_from_this();
    resolver_->resolve(hostname_, [thisPtr](const ultrantor::InetAddress &addr) {
        thisPtr->loop_->runInLoop([thisPtr, addr]() {
            if (addr.toIp() == "0.0.0.0")
            {
                LOG_ERROR << "Failed to resolve Redis hostname: "
                          << thisPtr->hostname_;
                if (thisPtr->disconnectCallback_)
                {
                    auto connPtr = thisPtr;
                    thisPtr->disconnectCallback_(std::move(connPtr));
                }
                return;
            }
            thisPtr->connectWithResolvedIp(addr.toIp());
        });
    });
}

void RedisConnection::connectWithResolvedIp(const std::string &ip)
{
    loop_->assertInLoopThread();

    redisContext_ = ::redisAsyncConnect(ip.c_str(), serverAddr_.toPort());
    status_ = ConnectStatus::kConnecting;
    // Bound hiredis reply allocation as early as the public reader struct
    // allows: maxelements is capped at 100000 elements per reply (well
    // above legitimate replies, far below the previous 4M element
    // allocation allowance). maxelements exists in every hiredis >= 1.0 (verified against
    // the v1.2.0/v1.3.0 headers shipped by CI distros). There is no
    // redisReaderSetMaxBulkLen-style API in hiredis (checked v1.2.0, v1.3.0
    // and master public headers), so a single oversize bulk can still grow
    // the reader buffer before the post-parse reply guard in handleResult
    // rejects it; that residual is documented, not hidden. maxdepth only
    // exists in hiredis >= 1.5.0.
    if (redisContext_ && redisContext_->c.reader)
    {
        redisContext_->c.reader->maxelements = 100000;
#if defined(HIREDIS_MAJOR) && \
    (HIREDIS_MAJOR > 1 || (HIREDIS_MAJOR == 1 && HIREDIS_MINOR >= 5))
        redisContext_->c.reader->maxdepth = 128;
#endif
    }
    if (!redisContext_ || redisContext_->err)
    {
        // redisAsyncConnect() returns NULL on allocation failure and a
        // context with err set on immediate connect failure. In BOTH
        // cases hiredis never fires its disconnect callback (REDIS_
        // CONNECTED was never set), so hiredis never frees the context:
        // free it here explicitly (redisAsyncFree is documented to free
        // even while connecting) and clear the pointer BEFORE any user
        // callback can drop the last reference, so the destructor can
        // never redisAsyncDisconnect() a dead or dangling context.
        if (redisContext_)
        {
            LOG_ERROR << "Error: " << redisContext_->errstr;
            handleDisconnect();
            redisAsyncFree(redisContext_);
            redisContext_ = nullptr;
        }
        else
        {
            LOG_ERROR << "redisAsyncConnect returned NULL (out of memory?)";
        }
        if (disconnectCallback_)
        {
            disconnectCallback_(shared_from_this());
        }
        return;
    }

    redisContext_->ev.addWrite = addWrite;
    redisContext_->ev.delWrite = delWrite;
    redisContext_->ev.addRead = addRead;
    redisContext_->ev.delRead = delRead;
    redisContext_->ev.cleanup = cleanup;
    redisContext_->ev.data = this;

    channel_ = std::make_unique<ultrantor::Channel>(loop_, redisContext_->c.fd);
    // Keep this connection alive for the whole Channel event batch:
    // callbacks can drop the last external reference (disconnect path),
    // and handleEventSafely reads Channel/owner state after callbacks.
    channel_->tie(shared_from_this());
    channel_->setReadCallback([this]() { handleRedisRead(); });
    channel_->setWriteCallback([this]() { handleRedisWrite(); });
    channel_->setErrorCallback([this]() { handleRedisError(); });
    redisAsyncSetConnectCallback(
        redisContext_, [](const redisAsyncContext *context, int status) {
            auto thisPtr = static_cast<RedisConnection *>(context->ev.data);
            if (status != REDIS_OK)
            {
                LOG_ERROR << "Failed to connect to " << thisPtr->hostname_
                          << ":" << thisPtr->serverAddr_.toPort() << "! "
                          << context->errstr;
                thisPtr->handleDisconnect();
                // Async connect failure: hiredis never fires the
                // disconnect callback (REDIS_CONNECTED was never set)
                // and never frees the context. Free it explicitly here,
                // before any user callback can drop the last reference;
                // the destructor then sees a cleared pointer. (After a
                // SUCCESSFUL connect, hiredis owns the free once its
                // disconnect callback fires — handleDisconnect() sets
                // status_=kEnd there, so this path only runs for
                // never-connected contexts.)
                if (thisPtr->redisContext_)
                {
                    redisAsyncFree(thisPtr->redisContext_);
                    thisPtr->redisContext_ = nullptr;
                }
                if (thisPtr->disconnectCallback_)
                {
                    thisPtr->disconnectCallback_(thisPtr->shared_from_this());
                }
            }
            else
            {
                LOG_TRACE << "Connected successfully to " << thisPtr->hostname_
                          << ":" << thisPtr->serverAddr_.toPort();
                if (thisPtr->password_.empty())
                {
                    if (thisPtr->db_ == 0)
                    {
                        thisPtr->status_ = ConnectStatus::kConnected;
                        if (thisPtr->connectCallback_)
                        {
                            thisPtr->connectCallback_(
                                thisPtr->shared_from_this());
                        }
                    }
                }
                else
                {
                    if (thisPtr->username_.empty())
                    {
                        std::weak_ptr<RedisConnection> weakThisPtr =
                            thisPtr->shared_from_this();
                        thisPtr->sendCommand(
                            [weakThisPtr](const RedisResult &r) {
                                auto thisPtr = weakThisPtr.lock();
                                if (!thisPtr)
                                    return;
                                if (r.asString() == "OK")
                                {
                                    if (thisPtr->db_ == 0)
                                    {
                                        thisPtr->status_ =
                                            ConnectStatus::kConnected;
                                        if (thisPtr->connectCallback_)
                                            thisPtr->connectCallback_(
                                                thisPtr->shared_from_this());
                                    }
                                }
                                else
                                {
                                    LOG_ERROR << r.asString();
                                    thisPtr->disconnect();
                                    thisPtr->status_ = ConnectStatus::kEnd;
                                }
                            },
                            [weakThisPtr](const std::exception &err) {
                                LOG_ERROR << err.what();
                                auto thisPtr = weakThisPtr.lock();
                                if (!thisPtr)
                                    return;
                                thisPtr->disconnect();
                                thisPtr->status_ = ConnectStatus::kEnd;
                            },
                            "auth %s",
                            thisPtr->password_.c_str());
                    }
                    else
                    {
                        std::weak_ptr<RedisConnection> weakThisPtr =
                            thisPtr->shared_from_this();
                        thisPtr->sendCommand(
                            [weakThisPtr](const RedisResult &r) {
                                auto thisPtr = weakThisPtr.lock();
                                if (!thisPtr)
                                    return;
                                if (r.asString() == "OK")
                                {
                                    if (thisPtr->db_ == 0)
                                    {
                                        thisPtr->status_ =
                                            ConnectStatus::kConnected;
                                        if (thisPtr->connectCallback_)
                                            thisPtr->connectCallback_(
                                                thisPtr->shared_from_this());
                                    }
                                }
                                else
                                {
                                    LOG_ERROR << r.asString();
                                    thisPtr->disconnect();
                                    thisPtr->status_ = ConnectStatus::kEnd;
                                }
                            },
                            [weakThisPtr](const std::exception &err) {
                                LOG_ERROR << err.what();
                                auto thisPtr = weakThisPtr.lock();
                                if (!thisPtr)
                                    return;
                                thisPtr->disconnect();
                                thisPtr->status_ = ConnectStatus::kEnd;
                            },
                            "auth %s %s",
                            thisPtr->username_.c_str(),
                            thisPtr->password_.c_str());
                    }
                }

                if (thisPtr->db_ != 0)
                {
                    LOG_TRACE << "redis db:" << thisPtr->db_;
                    std::weak_ptr<RedisConnection> weakThisPtr =
                        thisPtr->shared_from_this();
                    thisPtr->sendCommand(
                        [weakThisPtr](const RedisResult &r) {
                            auto thisPtr = weakThisPtr.lock();
                            if (!thisPtr)
                                return;
                            if (r.asString() == "OK")
                            {
                                thisPtr->status_ = ConnectStatus::kConnected;
                                if (thisPtr->connectCallback_)
                                {
                                    thisPtr->connectCallback_(
                                        thisPtr->shared_from_this());
                                }
                            }
                            else
                            {
                                LOG_ERROR << r.asString();
                                thisPtr->disconnect();
                                thisPtr->status_ = ConnectStatus::kEnd;
                            }
                        },
                        [weakThisPtr](const std::exception &err) {
                            LOG_ERROR << err.what();
                            auto thisPtr = weakThisPtr.lock();
                            if (!thisPtr)
                                return;
                            thisPtr->disconnect();
                            thisPtr->status_ = ConnectStatus::kEnd;
                        },
                        "select %u",
                        thisPtr->db_);
                }
            }
        });
    redisAsyncSetDisconnectCallback(
        redisContext_, [](const redisAsyncContext *context, int ) {
            auto thisPtr = static_cast<RedisConnection *>(context->ev.data);

            thisPtr->handleDisconnect();
            if (thisPtr->disconnectCallback_)
            {
                if (auto self = thisPtr->weak_from_this().lock())
                {
                    thisPtr->disconnectCallback_(std::move(self));
                }
            }

            LOG_TRACE << "Disconnected from "
                      << thisPtr->serverAddr_.toIpPort();
        });
}

void RedisConnection::handleDisconnect()
{
    LOG_TRACE << "handleDisconnect";
    disconnectRequested_.store(true);
    loop_->assertInLoopThread();
    while (!pendingCallbacks_.empty())
    {
        auto entry = std::move(pendingCallbacks_.front());
        pendingCallbacks_.pop_front();
        if (entry.exceptionCallback)
        {
            entry.exceptionCallback(
                RedisException(RedisErrorCode::kConnectionBroken,
                               "Connection is broken"));
        }
    }
    queuedBytes_ = 0;
    status_ = ConnectStatus::kEnd;
    if (channel_)
    {
        channel_->disableAll();
        channel_->remove();
    }
    if (redisContext_)
    {
        redisContext_->ev.addWrite = nullptr;
        redisContext_->ev.delWrite = nullptr;
        redisContext_->ev.addRead = nullptr;
        redisContext_->ev.delRead = nullptr;
        redisContext_->ev.cleanup = nullptr;
        redisContext_->ev.data = nullptr;
    }
}

void RedisConnection::addWrite(void *userData)
{
    auto thisPtr = static_cast<RedisConnection *>(userData);
    assert(thisPtr->channel_);
    thisPtr->channel_->enableWriting();
}

void RedisConnection::delWrite(void *userData)
{
    auto thisPtr = static_cast<RedisConnection *>(userData);
    assert(thisPtr->channel_);
    thisPtr->channel_->disableWriting();
}

void RedisConnection::addRead(void *userData)
{
    auto thisPtr = static_cast<RedisConnection *>(userData);
    assert(thisPtr->channel_);
    thisPtr->channel_->enableReading();
}

void RedisConnection::delRead(void *userData)
{
    auto thisPtr = static_cast<RedisConnection *>(userData);
    assert(thisPtr->channel_);
    thisPtr->channel_->disableReading();
}

void RedisConnection::cleanup(void * )
{
    LOG_TRACE << "cleanup";
}

void RedisConnection::handleRedisRead()
{
    if (status_ != ConnectStatus::kEnd)
    {
        redisAsyncHandleRead(redisContext_);
    }
}

void RedisConnection::handleRedisWrite()
{
    if (status_ != ConnectStatus::kEnd)
    {
        redisAsyncHandleWrite(redisContext_);
    }
}

void RedisConnection::handleRedisError()
{
    handleRedisRead();
    if (status_ == ConnectStatus::kEnd)
        return;
    size_t drained = 0;
#ifdef __linux__
    struct msghdr msg = {};
    while (::recvmsg(channel_->fd(), &msg, MSG_ERRQUEUE | MSG_DONTWAIT) >= 0)
        ++drained;
#endif
    if (drained > 0)
    {
        LOG_WARN << "Drained " << drained
                 << " queued error(s) from the Redis socket of " << hostname_
                 << ":" << serverAddr_.toPort();
    }
    else if (!unhandledErrorLogged_)
    {
        unhandledErrorLogged_ = true;
        LOG_WARN << "POLLERR on the Redis socket of " << hostname_ << ":"
                 << serverAddr_.toPort()
                 << " with no error to consume; the event loop may spin";
    }
}

void RedisConnection::sendCommandInLoop(
    const char *data,
    size_t len,
    RedisResultCallback &&resultCallback,
    RedisExceptionCallback &&exceptionCallback)
{
    if (!redisContext_ || status_ == ConnectStatus::kEnd ||
        status_ == ConnectStatus::kNone)
    {
        if (exceptionCallback)
        {
            exceptionCallback(RedisException(
                RedisErrorCode::kConnectionBroken, "Connection is broken"));
        }
        return;
    }
    const size_t commandLimit = maxCommandBytes_.load();
    if (len > commandLimit)
    {
        if (exceptionCallback)
        {
            exceptionCallback(RedisException(
                RedisErrorCode::kTooLarge,
                "redis command exceeds maximum formatted size"));
        }
        return;
    }
    const size_t pendingLimit = maxPendingCommands_.load();
    const size_t queuedLimit = maxQueuedBytes_.load();
    if (pendingCallbacks_.size() >= pendingLimit ||
        queuedBytes_ > queuedLimit || len > queuedLimit - queuedBytes_)
    {
        if (exceptionCallback)
        {
            exceptionCallback(RedisException(
                RedisErrorCode::kQueueFull,
                "redis command queue is full for this connection"));
        }
        return;
    }
    queuedBytes_ += len;
    pendingCallbacks_.push_back(PendingCallback{std::move(resultCallback),
                                                std::move(exceptionCallback),
                                                len});
    const int ret = redisAsyncFormattedCommand(
        redisContext_,
        [](redisAsyncContext *context, void *r, void * ) {
            auto thisPtr = static_cast<RedisConnection *>(context->ev.data);
            thisPtr->handleResult(static_cast<redisReply *>(r));
        },
        nullptr,
        data,
        len);
    if (ret != REDIS_OK)
    {
        auto entry = std::move(pendingCallbacks_.back());
        pendingCallbacks_.pop_back();
        queuedBytes_ = entry.bytes <= queuedBytes_
                           ? queuedBytes_ - entry.bytes
                           : 0;
        if (entry.exceptionCallback)
        {
            entry.exceptionCallback(
                RedisException(RedisErrorCode::kInternalError,
                               "failed to queue redis command"));
        }
        if (pendingCallbacks_.empty() && idleCallback_)
        {
            if (auto self = weak_from_this().lock())
            {
                idleCallback_(std::move(self));
            }
        }
    }
}

void RedisConnection::handleResult(redisReply *result)
{
    if (pendingCallbacks_.empty())
    {
        LOG_ERROR << "Redis reply without a pending command callback on "
                  << hostname_ << ":" << serverAddr_.toPort();
        return;
    }
    auto entry = std::move(pendingCallbacks_.front());
    pendingCallbacks_.pop_front();
    queuedBytes_ = entry.bytes <= queuedBytes_ ? queuedBytes_ - entry.bytes
                                                : 0;
    auto &commandCallback = entry.resultCallback;
    auto &exceptionCallback = entry.exceptionCallback;
    // Both callbacks are optional (every other invocation site in this
    // file null-checks them) and neither may throw through the hiredis C
    // callback into the event loop. A throwing result callback is
    // converted into a failure delivery when an exception callback exists.
    auto invokeException = [&exceptionCallback](RedisException error) {
        if (!exceptionCallback)
        {
            return;
        }
        try
        {
            exceptionCallback(std::move(error));
        }
        catch (const std::exception &e)
        {
            LOG_ERROR << "Redis exception callback threw: " << e.what();
        }
        catch (...)
        {
            LOG_ERROR << "Redis exception callback threw unknown exception";
        }
    };
    auto invokeResult = [&]() {
        if (!commandCallback)
        {
            return;
        }
        try
        {
            commandCallback(RedisResult(result));
        }
        catch (const std::exception &e)
        {
            LOG_ERROR << "Redis result callback threw: " << e.what();
            invokeException(RedisException(
                RedisErrorCode::kInternalError,
                std::string("redis result callback threw: ") + e.what()));
        }
        catch (...)
        {
            LOG_ERROR << "Redis result callback threw unknown exception";
            invokeException(RedisException(
                RedisErrorCode::kInternalError,
                "redis result callback threw unknown exception"));
        }
    };
    bool withinLimits = true;
    try
    {
        withinLimits = replyWithinLimits(result);
    }
    catch (...)
    {
        withinLimits = false;
    }
    if (!withinLimits)
    {
        invokeException(RedisException(
            RedisErrorCode::kTooLarge,
            "redis reply exceeds maximum reply size"));
    }
    else if (result && result->type != REDIS_REPLY_ERROR)
    {
        invokeResult();
    }
    else
    {
        if (result)
        {
            invokeException(RedisException(
                RedisErrorCode::kRedisError,
                std::string{result->str, result->len}));
        }
        else
        {
            invokeException(RedisException(RedisErrorCode::kConnectionBroken,
                                           "Network failure"));
        }
    }
    if (pendingCallbacks_.empty())
    {
        if (idleCallback_)
        {
            if (auto self = weak_from_this().lock())
            {
                try
                {
                    idleCallback_(std::move(self));
                }
                catch (const std::exception &e)
                {
                    LOG_ERROR << "Redis idle callback threw: " << e.what();
                }
                catch (...)
                {
                    LOG_ERROR << "Redis idle callback threw unknown exception";
                }
            }
        }
    }
}

void RedisConnection::disconnect()
{
    if (disconnectRequested_.exchange(true))
    {
        return;
    }
    auto thisPtr = shared_from_this();
    loop_->queueInLoop([thisPtr]() {
        if (thisPtr->redisContext_)
        {
            redisAsyncDisconnect(thisPtr->redisContext_);
        }
    });
}

void RedisConnection::sendSubscribe(
    const std::shared_ptr<SubscribeContext> &subCtx)
{
    if (loop_->isInLoopThread())
    {
        sendSubscribeInLoop(subCtx);
    }
    else
    {
        auto selfPtr = shared_from_this();
        loop_->queueInLoop([this, selfPtr, subCtx]() {
            (void)selfPtr;
            sendSubscribeInLoop(subCtx);
        });
    }
}

void RedisConnection::sendUnsubscribe(
    const std::shared_ptr<SubscribeContext> &subCtx)
{
    if (loop_->isInLoopThread())
    {
        sendUnsubscribeInLoop(subCtx);
    }
    else
    {
        auto selfPtr = shared_from_this();
        loop_->queueInLoop([this, selfPtr, subCtx]() {
            (void)selfPtr;
            sendUnsubscribeInLoop(subCtx);
        });
    }
}

void RedisConnection::sendSubscribeInLoop(
    const std::shared_ptr<SubscribeContext> &subCtx)
{
    if (!redisContext_ || status_ == ConnectStatus::kEnd)
    {
        return;
    }
    if (!subCtx->alive())
    {
        return;
    }
    subContexts_.emplace(subCtx->contextId(), subCtx);
    redisAsyncFormattedCommand(
        redisContext_,
        [](redisAsyncContext *context, void *r, void *subCtx) {
            auto thisPtr = static_cast<RedisConnection *>(context->ev.data);
            thisPtr->handleSubscribeResult(static_cast<redisReply *>(r),
                                           static_cast<SubscribeContext *>(
                                               subCtx));
        },
        subCtx.get(),
        subCtx->subscribeCommand().c_str(),
        subCtx->subscribeCommand().size());
}

void RedisConnection::sendUnsubscribeInLoop(
    const std::shared_ptr<SubscribeContext> &subCtx)
{
    if (!redisContext_ || status_ == ConnectStatus::kEnd)
    {
        return;
    }
    redisAsyncFormattedCommand(
        redisContext_,
        [](redisAsyncContext *context, void *r, void *subCtx) {
            auto thisPtr = static_cast<RedisConnection *>(context->ev.data);
            thisPtr->handleSubscribeResult(static_cast<redisReply *>(r),
                                           static_cast<SubscribeContext *>(
                                               subCtx));
        },
        subCtx.get(),
        subCtx->unsubscribeCommand().c_str(),
        subCtx->unsubscribeCommand().size());
}

void RedisConnection::handleSubscribeResult(redisReply *result,
                                            SubscribeContext *subCtx)
{
    bool subscribeWithinLimits = true;
    try
    {
        subscribeWithinLimits = replyWithinLimits(result);
    }
    catch (...)
    {
        subscribeWithinLimits = false;
    }
    if (result && !subscribeWithinLimits)
    {
        LOG_ERROR << "Redis subscribe reply exceeds maximum reply size on "
                  << hostname_ << ":" << serverAddr_.toPort()
                  << " (dropped)";
        if (idleCallback_)
        {
            if (auto self = weak_from_this().lock())
            {
                try
                {
                    idleCallback_(std::move(self));
                }
                catch (const std::exception &e)
                {
                    LOG_ERROR << "Redis idle callback threw: " << e.what();
                }
                catch (...)
                {
                    LOG_ERROR << "Redis idle callback threw unknown exception";
                }
            }
        }
        return;
    }
    if (!subCtx)
    {
        LOG_ERROR << "Redis subscribe reply without a subscription context "
                     "on "
                  << hostname_ << ":" << serverAddr_.toPort()
                  << " (dropped)";
    }
    else if (result && result->type == REDIS_REPLY_ARRAY &&
             result->elements >= 3 &&
        result->element[0]->type == REDIS_REPLY_STRING)
    {
        const char *type = result->element[0]->str;
        int isPattern = (type[0] == 'p' || type[0] == 'P') ? 1 : 0;
        if (isPattern)
        {
            type += 1;
        }
        if (strcasecmp(type, "message") == 0)
        {
            if (!subCtx->alive())
            {
                LOG_DEBUG << "Subscribe callback receive message, but "
                             "context is no longer alive";
                return;
            }
            std::string channel(result->element[1 + isPattern]->str,
                                result->element[1 + isPattern]->len);
            std::string message(result->element[2 + isPattern]->str,
                                result->element[2 + isPattern]->len);
            // onMessage restores its callback list then rethrows a throwing
            // user callback; never let that unwind through hiredis.
            try
            {
                subCtx->onMessage(channel, message);
            }
            catch (const std::exception &e)
            {
                LOG_ERROR << "Redis subscribe message callback threw: "
                          << e.what();
            }
            catch (...)
            {
                LOG_ERROR
                    << "Redis subscribe message callback threw unknown "
                       "exception";
            }
            return;
        }

        std::string channel(result->element[1]->str, result->element[1]->len);
        long long number = result->element[2]->integer;
        if (strcasecmp(type, "subscribe") == 0)
        {
            subCtx->markSubscribed();
            subCtx->onSubscribe(channel, number);
        }
        else if (strcasecmp(type, "unsubscribe") == 0)
        {
            subCtx->onUnsubscribe(channel, number);
            // Mark the context unsubscribed for dedup purposes (F18) in
            // addition to dropping it from this connection's map.
            subCtx->markUnsubscribed();
            subContexts_.erase(subCtx->contextId());
        }
        else
        {
            LOG_ERROR << "Unknown redis response: " << result->element[0]->str;
        }
    }
    else if (!result)
    {
        LOG_DEBUG << "Empty result (connection lost)";
    }
    else if (result->type == REDIS_REPLY_ERROR)
    {
        LOG_ERROR << "Subscribe callback receive error result: " << result->str;
    }
    else
    {
        LOG_ERROR << "Subscribe callback receive error result type: "
                  << result->type;
    }
    if (idleCallback_)
    {
        if (auto self = weak_from_this().lock())
        {
            try
            {
                idleCallback_(std::move(self));
            }
            catch (const std::exception &e)
            {
                LOG_ERROR << "Redis idle callback threw: " << e.what();
            }
            catch (...)
            {
                LOG_ERROR << "Redis idle callback threw unknown exception";
            }
        }
    }
}
