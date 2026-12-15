#include "HttpResponseParser.h"
#include "HttpResponseImpl.h"
#include "HttpUtils.h"
#include <ultrantor/utils/Logger.h>
#include <ultrantor/utils/MsgBuffer.h>
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <limits>
#include <string_view>

using namespace ultrantor;
using namespace drogon;
/* Mirror the WebSocketConnectionImpl gate: GCC/Clang can emit the
 * AVX2 bodies via target attributes on portable builds, and the
 * runtime CPUID dispatch inside decides whether they run. MSVC
 * still requires an explicit /arch:AVX2 (__AVX2__) because it has
 * no target-attribute equivalent here. */
#if (defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || \
     defined(_M_IX86)) && \
    (defined(__GNUC__) || defined(__clang__) || defined(__AVX2__))
#define DROGON_PARSER_AVX2 1
#include <immintrin.h>
#if defined(_MSC_VER) && !defined(__GNUC__) && !defined(__clang__)
#include <intrin.h>
#endif
#endif
#include <cstdint>
#include <cstring>

static bool wordHasByte(uint64_t word, char c)
{
    const uint64_t needle =
        uint64_t{0x0101010101010101ULL} *
        static_cast<uint64_t>(static_cast<unsigned char>(c));
    const uint64_t x = word ^ needle;
    return ((x - uint64_t{0x0101010101010101ULL}) & ~x &
            uint64_t{0x8080808080808080ULL}) != 0;
}
static uint64_t loadWordBytes(const char *p)
{
    uint64_t word = 0;
    std::memcpy(&word, p, sizeof(word));
    return word;
}
static const char *findCharSwar(const char *begin, const char *end, char c)
{
    const char *p = begin;
    while (end - p >= 8)
    {
        if (wordHasByte(loadWordBytes(p), c))
        {
            for (int i = 0; i < 8; ++i)
            {
                if (p[i] == c)
                    return p + i;
            }
        }
        p += 8;
    }
    for (; p != end; ++p)
    {
        if (*p == c)
            return p;
    }
    return end;
}
#if defined(DROGON_PARSER_AVX2)
static bool parserDetectAvx2()
{
#if defined(_MSC_VER) && !defined(__GNUC__) && !defined(__clang__)
    int regs[4] = {0, 0, 0, 0};
    __cpuidex(regs, 1);
    const unsigned int ecx = static_cast<unsigned int>(regs[2]);
    const bool hasAvx = (ecx & (1u << 28)) != 0;
    const bool hasOsxSave = (ecx & (1u << 27)) != 0;
    if (!hasAvx || !hasOsxSave)
        return false;
    if ((_xgetbv(0) & 0x6u) != 0x6u)
        return false;
    __cpuidex(regs, 7);
    return (static_cast<unsigned int>(regs[1]) & (1u << 5)) != 0;
#else
    return __builtin_cpu_supports("avx2") != 0;
#endif
}
static bool parserCpuHasAvx2()
{
    static const bool hasAvx2 = parserDetectAvx2();
    return hasAvx2;
}
static unsigned firstBitIndex(uint32_t mask)
{
#if defined(_MSC_VER) && !defined(__GNUC__) && !defined(__clang__)
    unsigned long idx = 0;
    _BitScanForward(&idx, mask);
    return static_cast<unsigned>(idx);
#else
    return static_cast<unsigned>(__builtin_ctz(mask));
#endif
}
#if defined(__GNUC__) || defined(__clang__)
__attribute__((target("avx2")))
#endif
static const char *findCharAvx2Blocks(const char *begin,
                                      const char *end,
                                      char c)
{
    const __m256i needle = _mm256_set1_epi8(c);
    for (const char *p = begin; p + 32 <= end; p += 32)
    {
        const __m256i chunk = _mm256_loadu_si256(
            reinterpret_cast<const __m256i *>(p));
        uint32_t mask = static_cast<uint32_t>(
            _mm256_movemask_epi8(_mm256_cmpeq_epi8(chunk, needle)));
        if (mask != 0)
            return p + firstBitIndex(mask);
    }
    return nullptr;
}
#if defined(__GNUC__) || defined(__clang__)
__attribute__((target("avx2")))
#endif
static const char *findCRLFAvx2Blocks(const char *begin, const char *end)
{
    const __m256i needle = _mm256_set1_epi8('\r');
    for (const char *p = begin; p + 32 <= end; p += 32)
    {
        const __m256i chunk = _mm256_loadu_si256(
            reinterpret_cast<const __m256i *>(p));
        uint32_t mask = static_cast<uint32_t>(
            _mm256_movemask_epi8(_mm256_cmpeq_epi8(chunk, needle)));
        while (mask != 0)
        {
            const char *q = p + firstBitIndex(mask);
            if (q + 1 < end && q[1] == '\n')
                return q;
            mask &= mask - 1;
        }
    }
    return nullptr;
}
static const char *avx2BlockBoundary(const char *begin, const char *end)
{
    return begin + ((end - begin) / 32) * 32;
}
#endif
static const char *findCharRange(const char *begin, const char *end, char c)
{
#if defined(DROGON_PARSER_AVX2)
    if (parserCpuHasAvx2() && end - begin >= 32)
    {
        if (const char *hit = findCharAvx2Blocks(begin, end, c))
            return hit;
        begin = avx2BlockBoundary(begin, end);
    }
#endif
    return findCharSwar(begin, end, c);
}
static const char *findCRLFRange(const char *begin, const char *end)
{
#if defined(DROGON_PARSER_AVX2)
    if (parserCpuHasAvx2() && end - begin >= 32)
    {
        if (const char *hit = findCRLFAvx2Blocks(begin, end))
            return hit;
        begin = avx2BlockBoundary(begin, end);
    }
#endif
    const char *p = begin;
    while (end - p >= 8)
    {
        if (wordHasByte(loadWordBytes(p), '\r'))
        {
            for (int i = 0; i < 8; ++i)
            {
                const char *q = p + i;
                if (*q == '\r' && q + 1 < end && q[1] == '\n')
                    return q;
            }
        }
        p += 8;
    }
    for (; p < end; ++p)
    {
        if (*p == '\r' && p + 1 < end && p[1] == '\n')
            return p;
    }
    return nullptr;
}
static const char *findCRLFInBuffer(const ultrantor::MsgBuffer *buf)
{
    return findCRLFRange(buf->peek(), buf->beginWrite());
}

static bool lastTransferCodingIsChunked(const std::string &value)
{
    const auto lastEnd = value.find_last_not_of(" \t");
    if (lastEnd == std::string::npos)
        return false;
    const auto comma = value.rfind(',', lastEnd);
    auto begin = (comma == std::string::npos) ? 0 : comma + 1;
    while (begin <= lastEnd && (value[begin] == ' ' || value[begin] == '\t'))
        ++begin;
    std::string_view coding(value.data() + begin, lastEnd - begin + 1);
    const auto semicolon = coding.find(';');
    if (semicolon != std::string_view::npos)
        coding = coding.substr(0, semicolon);
    while (!coding.empty() && (coding.back() == ' ' || coding.back() == '\t'))
        coding.remove_suffix(1);
    return drogon::utils::ci_equals(coding, "chunked");
}
static bool parseChunkSizeLine(std::string_view line, size_t &out)
{
    size_t value = 0;
    size_t i = 0;
    bool any = false;
    for (; i < line.size(); ++i)
    {
        const char c = line[i];
        size_t digit;
        if (c >= '0' && c <= '9')
            digit = static_cast<size_t>(c - '0');
        else if (c >= 'a' && c <= 'f')
            digit = static_cast<size_t>(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F')
            digit = static_cast<size_t>(c - 'A' + 10);
        else
            break;
        any = true;
        if (value > ((std::numeric_limits<size_t>::max)() - digit) / 16)
            return false;
        value = value * 16 + digit;
    }
    if (!any)
        return false;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t'))
        ++i;
    if (i < line.size() && line[i] != ';')
        return false;
    for (; i < line.size(); ++i)
    {
        const unsigned char c = static_cast<unsigned char>(line[i]);
        if ((c < 0x20 && c != '\t') || c == 0x7F)
            return false;
    }
    out = value;
    return true;
}

void HttpResponseParser::reset()
{
    status_ = HttpResponseParseStatus::kExpectResponseLine;
    responsePtr_.reset(new HttpResponseImpl);
    parseResponseForHeadMethod_ = false;
    leftBodyLength_ = 0;
    currentChunkLength_ = 0;
    headerSize_ = 0;
    headerCount_ = 0;
    bodySize_ = 0;
    trailerCount_ = 0;
    trailerSize_ = 0;
}

bool HttpResponseParser::appendBody(const char *data, size_t len)
{
    if (maxBodySize_ != 0 &&
        (bodySize_ > maxBodySize_ || len > maxBodySize_ - bodySize_))
    {
        return false;
    }
    if (!responsePtr_->bodyPtr_)
    {
        responsePtr_->bodyPtr_ =
            std::make_shared<HttpMessageStringBody>();
    }
    responsePtr_->bodyPtr_->append(data, len);
    bodySize_ += len;
    return true;
}

size_t HttpResponseParser::bufferedBodyBytes() const
{
    return responsePtr_ ? responsePtr_->getBodyLength() : 0;
}

size_t HttpResponseParser::bufferedHeaderCount() const
{
    return responsePtr_ ? responsePtr_->headers().size() : 0;
}

size_t HttpResponseParser::retainedBytesEstimate() const
{
    return bufferedBodyBytes() + bufferedHeaderCount() * 64;
}

HttpResponseParser::HttpResponseParser(const ultrantor::TcpConnectionPtr &connPtr)
    : status_(HttpResponseParseStatus::kExpectResponseLine),
      responsePtr_(new HttpResponseImpl),
      conn_(connPtr)
{
}

bool HttpResponseParser::processResponseLine(const char *begin, const char *end)
{
    std::string_view remain(begin, static_cast<size_t>(end - begin));
    const char *spacePtr =
        findCharRange(remain.data(), remain.data() + remain.size(), ' ');
    if (spacePtr == remain.data() + remain.size())
        return false;
    const auto versionEnd =
        static_cast<size_t>(spacePtr - remain.data());

    const auto version = remain.substr(0, versionEnd);
    if (version == "HTTP/1.1")
        responsePtr_->setVersion(Version::kHttp11);
    else if (version == "HTTP/1.0")
        responsePtr_->setVersion(Version::kHttp10);
    else
        return false;

    remain.remove_prefix(versionEnd + 1);
    if (remain.size() < 3 || (remain.size() > 3 && remain[3] != ' '))
        return false;

    const auto statusCode = remain.substr(0, 3);
    if (!std::all_of(statusCode.begin(), statusCode.end(), [](char c) {
            return c >= '0' && c <= '9';
        }))
        return false;

    const int code = (statusCode[0] - '0') * 100 + (statusCode[1] - '0') * 10 +
                     (statusCode[2] - '0');
    responsePtr_->setStatusCode(static_cast<HttpStatusCode>(code));
    return true;
}

bool HttpResponseParser::parseResponseOnClose()
{
    if (status_ == HttpResponseParseStatus::kExpectClose)
    {
        status_ = HttpResponseParseStatus::kGotAll;
        return true;
    }
    return false;
}

bool HttpResponseParser::shouldCloseConnection() const
{
    return status_ == HttpResponseParseStatus::kExpectClose ||
           (status_ != HttpResponseParseStatus::kExpectResponseLine &&
            status_ != HttpResponseParseStatus::kExpectHeaders &&
            responsePtr_->ifCloseConnection());
}
bool HttpResponseParser::parseResponse(MsgBuffer *buf, bool forConnect)
{
    bool ok = true;
    bool hasMore = true;
    while (hasMore)
    {
        if (status_ == HttpResponseParseStatus::kExpectResponseLine)
        {
            const char *crlf = findCRLFInBuffer(buf);
            if (maxHeaderSize_ != 0)
            {
                const size_t lineSize =
                    crlf ? crlf - buf->peek() + 2 : buf->readableBytes();
                if (lineSize > maxHeaderSize_ - headerSize_)
                    return false;
                if (crlf)
                    headerSize_ += lineSize;
            }
            if (crlf)
            {
                ok = processResponseLine(buf->peek(), crlf);
                if (ok)
                {
                    buf->retrieveUntil(crlf + 2);
                    status_ = HttpResponseParseStatus::kExpectHeaders;
                }
                else
                {
                    hasMore = false;
                }
            }
            else
            {
                hasMore = false;
            }
        }
        else if (status_ == HttpResponseParseStatus::kExpectHeaders)
        {
            const char *crlf = findCRLFInBuffer(buf);
            if (maxHeaderSize_ != 0)
            {
                const size_t lineSize =
                    crlf ? crlf - buf->peek() + 2 : buf->readableBytes();
                if (lineSize > maxHeaderSize_ - headerSize_)
                    return false;
                if (crlf)
                    headerSize_ += lineSize;
            }
            if (crlf)
            {
                const std::string_view line(buf->peek(), crlf - buf->peek());
                if (!line.empty())
                {
                    if (++headerCount_ > kMaxHeaderCount)
                        return false;
                    if (forConnect)
                    {
                        const auto code =
                            static_cast<int>(responsePtr_->statusCode());
                        if (code >= 200 && code < 300 &&
                            (internal::startsWithIgnoreCase(
                                 line, "content-length:") ||
                             internal::startsWithIgnoreCase(
                                 line, "transfer-encoding:")))
                        {
                            buf->retrieveUntil(crlf + 2);
                            continue;
                        }
                    }
                    if (!responsePtr_->addHeader(line))
                    {
                        return false;
                    }
                }
                else
                {
                    const auto code =
                        static_cast<int>(responsePtr_->statusCode());
                    const auto &headers = responsePtr_->headers();
                    const auto lenIt = headers.find("content-length");
                    const auto encodeIt = headers.find("transfer-encoding");
                    const auto &connection =
                        responsePtr_->getHeaderBy("connection");
                    responsePtr_->setCloseConnectionInternal(
                        containsHttpToken(connection, "close") ||
                        (responsePtr_->version() == Version::kHttp10 &&
                         !containsHttpToken(connection, "keep-alive")));
                    const bool hasLen = lenIt != headers.end();
                    const bool hasEncode =
                        encodeIt != headers.end() && !encodeIt->second.empty();

                    if (forConnect || parseResponseForHeadMethod_)
                    {
                        leftBodyLength_ = 0;
                        status_ = HttpResponseParseStatus::kGotAll;
                        hasMore = false;
                    }
                    else if (code == k204NoContent || code == k304NotModified ||
                             (code >= 100 && code < 200 &&
                              code != k101SwitchingProtocols))
                    {
                        status_ = HttpResponseParseStatus::kGotAll;
                        hasMore = false;
                    }
                    else if (code == k101SwitchingProtocols)
                    {
                        if (drogon::utils::ci_equals(responsePtr_->getHeaderBy("upgrade"),
                                             "websocket"))
                        {
                            status_ = HttpResponseParseStatus::kGotAll;
                            hasMore = false;
                        }
                        else
                        {
                            status_ = HttpResponseParseStatus::kExpectClose;
                            if (auto connPtr = conn_.lock())
                                connPtr->shutdown();
                        }
                    }
                    else if (hasLen && hasEncode)
                    {
                        return false;
                    }
                    else if (hasEncode)
                    {
                        if (lastTransferCodingIsChunked(encodeIt->second))
                        {
                            status_ = HttpResponseParseStatus::kExpectChunkLen;
                        }
                        else
                        {
                            status_ = HttpResponseParseStatus::kExpectClose;
                            if (auto connPtr = conn_.lock())
                                connPtr->shutdown();
                        }
                    }
                    else if (hasLen)
                    {
                        if (!parseContentLength(lenIt->second, leftBodyLength_))
                        {
                            return false;
                        }
                        status_ = HttpResponseParseStatus::kExpectBody;
                    }
                    else
                    {
                        status_ = HttpResponseParseStatus::kExpectClose;
                        if (auto connPtr = conn_.lock())
                            connPtr->shutdown();
                    }
                }
                buf->retrieveUntil(crlf + 2);
            }
            else
            {
                hasMore = false;
            }
        }
        else if (status_ == HttpResponseParseStatus::kExpectBody)
        {
            if (buf->readableBytes() == 0)
            {
                if (leftBodyLength_ == 0)
                {
                    status_ = HttpResponseParseStatus::kGotAll;
                }
                break;
            }
            if (!responsePtr_->bodyPtr_)
            {
                responsePtr_->bodyPtr_ =
                    std::make_shared<HttpMessageStringBody>();
            }
            if (leftBodyLength_ >= buf->readableBytes())
            {
                leftBodyLength_ -= buf->readableBytes();

                if (!appendBody(buf->peek(), buf->readableBytes()))
                    return false;
                buf->retrieveAll();
            }
            else
            {
                if (!appendBody(buf->peek(), leftBodyLength_))
                    return false;
                buf->retrieve(leftBodyLength_);
                leftBodyLength_ = 0;
            }
            if (leftBodyLength_ == 0)
            {
                status_ = HttpResponseParseStatus::kGotAll;
                LOG_TRACE << "post got all:len=" << leftBodyLength_;
                LOG_TRACE << "content(END)";
                hasMore = false;
            }
        }
        else if (status_ == HttpResponseParseStatus::kExpectClose)
        {
            if (!responsePtr_->bodyPtr_)
            {
                responsePtr_->bodyPtr_ =
                    std::make_shared<HttpMessageStringBody>();
            }
            if (!appendBody(buf->peek(), buf->readableBytes()))
                return false;
            buf->retrieveAll();
            break;
        }
        else if (status_ == HttpResponseParseStatus::kExpectChunkLen)
        {
            const char *crlf = findCRLFInBuffer(buf);
            if (crlf)
            {
                if (static_cast<size_t>(crlf - buf->peek()) >
                    kMaxChunkLenLineSize)
                {
                    return false;
                }
                const std::string_view len(buf->peek(),
                                           crlf - buf->peek());
                if (!parseChunkSizeLine(len, currentChunkLength_) ||
                    currentChunkLength_ >
                        (std::numeric_limits<size_t>::max)() - 2)
                {
                    return false;
                }
                // Reject a declared chunk that cannot fit the remaining
                // body budget up front, instead of buffering it all in
                // the socket buffer before appendBody ever sees it.
                if (maxBodySize_ != 0 &&
                    currentChunkLength_ >
                        (bodySize_ <= maxBodySize_
                             ? maxBodySize_ - bodySize_
                             : 0))
                {
                    return false;
                }
                if (currentChunkLength_ != 0)
                {
                    status_ = HttpResponseParseStatus::kExpectChunkBody;
                }
                else
                {
                    status_ = HttpResponseParseStatus::kExpectLastEmptyChunk;
                }
                buf->retrieveUntil(crlf + 2);
            }
            else
            {
                if (buf->readableBytes() > kMaxChunkLenLineSize + 2)
                {
                    return false;
                }
                hasMore = false;
            }
        }
        else if (status_ == HttpResponseParseStatus::kExpectChunkBody)
        {
            // Consume incrementally as bytes arrive instead of waiting
            // for the whole chunk: a peer dripping a huge chunk slowly
            // otherwise grows the socket buffer without bound while
            // appendBody (and its cap check) never runs.
            if (buf->readableBytes() == 0)
            {
                hasMore = false;
            }
            else
            {
                const size_t take =
                    buf->readableBytes() < currentChunkLength_
                        ? buf->readableBytes()
                        : currentChunkLength_;
                if (!appendBody(buf->peek(), take))
                    return false;
                buf->retrieve(take);
                currentChunkLength_ -= take;
                if (currentChunkLength_ == 0)
                {
                    status_ = HttpResponseParseStatus::kExpectChunkBodyCrlf;
                }
            }
        }
        else if (status_ == HttpResponseParseStatus::kExpectChunkBodyCrlf)
        {
            if (buf->readableBytes() >= 2)
            {
                if (*(buf->peek()) == '\r' && *(buf->peek() + 1) == '\n')
                {
                    buf->retrieve(2);
                    status_ = HttpResponseParseStatus::kExpectChunkLen;
                }
                else
                {
                    buf->retrieveAll();
                    return false;
                }
            }
            else
            {
                hasMore = false;
            }
        }
        else if (status_ == HttpResponseParseStatus::kExpectLastEmptyChunk)
        {
            const char *crlf = findCRLFInBuffer(buf);
            if (crlf)
            {
                const bool emptyLine = (crlf == buf->peek());
                if (!emptyLine)
                {
                    const size_t lineWithCrlf =
                        static_cast<size_t>(crlf - buf->peek()) + 2;
                    if (++trailerCount_ > kMaxTrailerCount ||
                        lineWithCrlf > kMaxTrailerSize - trailerSize_)
                    {
                        return false;
                    }
                    trailerSize_ += lineWithCrlf;
                }
                buf->retrieveUntil(crlf + 2);
                if (emptyLine)
                {
                    status_ = HttpResponseParseStatus::kGotAll;
                    responsePtr_->addHeader(
                        "content-length",
                        std::to_string(responsePtr_->getBody().length()));
                    responsePtr_->removeHeaderBy("transfer-encoding");
                    break;
                }
            }
            else
            {
                if (buf->readableBytes() > kMaxTrailerSize - trailerSize_)
                    return false;
                hasMore = false;
            }
        }
    }
    return ok;
}
