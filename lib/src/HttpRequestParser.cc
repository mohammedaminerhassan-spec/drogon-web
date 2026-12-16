#include "HttpRequestParser.h"
#include <drogon/HttpTypes.h>
#include <ultrantor/utils/Logger.h>
#include <ultrantor/utils/MsgBuffer.h>
#include <algorithm>
#include <cerrno>
#include <cctype>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <string_view>
#include "HttpAppFrameworkImpl.h"
#include "HttpRequestImpl.h"
#include "HttpResponseImpl.h"
#include "HttpUtils.h"

using namespace ultrantor;
using namespace drogon;

static constexpr size_t CRLF_LEN = 2;
static constexpr size_t METHOD_MAX_LEN = 7;
static constexpr size_t TRUNK_LEN_MAX_LEN = 16;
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
enum class LineScanResult
{
    kFound,
    kNeedMore,
    kBareLf,
};

static LineScanResult scanLineForCRLF(const char *begin,
                                      const char *end,
                                      size_t resumeOffset,
                                      const char *&crlfOut,
                                      size_t &nextResume)
{
    const size_t len = static_cast<size_t>(end - begin);
    if (resumeOffset > len)
        resumeOffset = len;
    const char *p = begin + resumeOffset;
    while (end - p >= 8)
    {
        const uint64_t word = loadWordBytes(p);
        if (wordHasByte(word, '\r') || wordHasByte(word, '\n'))
        {
            for (int i = 0; i < 8; ++i)
            {
                const char *q = p + i;
                if (*q == '\n' && (q == begin || q[-1] != '\r'))
                    return LineScanResult::kBareLf;
                if (*q == '\r' && q + 1 < end && q[1] == '\n')
                {
                    crlfOut = q;
                    return LineScanResult::kFound;
                }
            }
        }
        p += 8;
    }
    for (; p < end; ++p)
    {
        if (*p == '\n' && (p == begin || p[-1] != '\r'))
            return LineScanResult::kBareLf;
        if (*p == '\r' && p + 1 < end && p[1] == '\n')
        {
            crlfOut = p;
            return LineScanResult::kFound;
        }
    }
    nextResume = len > 0 ? len - 1 : 0;
    if (nextResume < resumeOffset)
        nextResume = resumeOffset;
    return LineScanResult::kNeedMore;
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

static bool trailerFieldEquals(std::string_view field, const char *expected)
{
    const size_t len = std::char_traits<char>::length(expected);
    if (field.size() != len)
        return false;
    for (size_t i = 0; i < len; ++i)
    {
        if (tolower(static_cast<unsigned char>(field[i])) !=
            tolower(static_cast<unsigned char>(expected[i])))
            return false;
    }
    return true;
}
static bool isValidTrailerLine(std::string_view line)
{
    const auto colon = line.find(':');
    if (colon == std::string_view::npos || colon == 0)
        return false;
    auto field = line.substr(0, colon);
    while (!field.empty() &&
           (field.back() == ' ' || field.back() == '\t'))
        field.remove_suffix(1);
    auto value = line.substr(colon + 1);
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
        value.remove_prefix(1);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t'))
        value.remove_suffix(1);
    if (!isValidHeader(field, value))
        return false;
    if (trailerFieldEquals(field, "content-length") ||
        trailerFieldEquals(field, "transfer-encoding") ||
        trailerFieldEquals(field, "host") ||
        trailerFieldEquals(field, "trailer"))
        return false;
    return true;
}

// Strips an optional ":port" suffix from a host/authority value
// (bracket-aware for IPv6 literals) so "host", "host:80" and
// "[::1]:443" compare on the hostname alone. An explicit port on one
// side only is tolerated: the hostname is what matters for the
// host-confusion cross-check.
static std::string_view stripHostPort(std::string_view host)
{
    if (host.empty())
        return host;
    if (host.front() == '[')
    {
        const auto close = host.find(']');
        if (close == std::string_view::npos)
            return host;
        const auto colon = host.find(':', close);
        if (colon != std::string_view::npos)
            return host.substr(0, colon);
        return host;
    }
    const auto colon = host.rfind(':');
    if (colon != std::string_view::npos)
        return host.substr(0, colon);
    return host;
}

static bool authorityMatchesHost(std::string_view authority,
                                 std::string_view host)
{
    return drogon::utils::ci_equals(stripHostPort(authority),
                                    stripHostPort(host));
}

HttpRequestParser::HttpRequestParser(const ultrantor::TcpConnectionPtr &connPtr)
    : status_(HttpRequestParseStatus::kExpectMethod),
      loop_(connPtr->getLoop()),
      conn_(connPtr)
{
}

bool HttpRequestParser::processRequestLine(const char *begin, const char *end)
{
    bool succeed = false;
    const char *start = begin;
    const char *space = findCharRange(start, end, ' ');
    if (space != end)
    {
        const char *slash = std::find(start, space, '/');
        if (slash != start && slash + 1 < space && *(slash + 1) == '/')
        {
            // Absolute-form request target ("GET http://host/path").
            // Capture the authority so the post-header stage can
            // cross-check it against Host; previously it was silently
            // discarded, which allowed proxy-chain host-confusion
            // (the authority pointed at one host while Host/path named
            // another). The authority is owned by the request.
            const char *authorityBegin = slash + 2;
            const char *authorityEnd = std::find(authorityBegin, space, '/');
            request_->setAbsoluteFormAuthority(
                std::string_view(authorityBegin,
                                 static_cast<size_t>(authorityEnd -
                                                     authorityBegin)));
            slash = authorityEnd;
        }
        const char *question = std::find(slash, space, '?');
        for (const char *p = slash; p != space; ++p)
        {
            const unsigned char c = static_cast<unsigned char>(*p);
            if (c < 0x20 || c == 0x7F)
                return false;
        }
        if (slash != space)
        {
            request_->setPath(slash, question);
        }
        else
        {
            request_->setPath("/");
        }
        if (question != space)
        {
            request_->setQuery(question + 1, space);
        }
        start = space + 1;
        succeed = end - start == 8 && std::equal(start, end - 1, "HTTP/1.");
        if (succeed)
        {
            if (*(end - 1) == '1')
            {
                request_->setVersion(Version::kHttp11);
            }
            else if (*(end - 1) == '0')
            {
                request_->setVersion(Version::kHttp10);
            }
            else
            {
                succeed = false;
            }
        }
    }
    return succeed;
}

void HttpRequestParser::recyclePooledRequest(HttpRequestImpl *p)
{
    assert(loop_->isInLoopThread());
    const bool retainable = p->content_.capacity() <= 64 * 1024;
    p->reset();
    if (retainable && requestsPool_.size() < kMaxPooledRequests)
    {
        requestsPool_.emplace_back(makeRequestForPool(p));
    }
    else
    {
        delete p;
    }
}

HttpRequestImplPtr HttpRequestParser::makeRequestForPool(HttpRequestImpl *ptr)
{
    return std::shared_ptr<HttpRequestImpl>(
        ptr, [weakPtr = weak_from_this()](HttpRequestImpl *p) {
            auto thisPtr = weakPtr.lock();
            if (!thisPtr)
            {
                delete p;
                return;
            }
            if (thisPtr->loop_->isInLoopThread())
            {
                thisPtr->recyclePooledRequest(p);
            }
            else
            {
                auto &loop = thisPtr->loop_;
                loop->queueInLoop([thisPtr = std::move(thisPtr), p]() {
                    thisPtr->recyclePooledRequest(p);
                });
            }
        });
}

void HttpRequestParser::reset()
{
    assert(loop_->isInLoopThread());
    pendingStream_.reset();
    remainContentLength_ = 0;
    currentChunkLength_ = 0;
    headerSectionSize_ = 0;
    headerCount_ = 0;
    scanResume_ = 0;
    if (requestDeadlineArmed_)
    {
        loop_->invalidateTimer(requestDeadlineTimer_);
        requestDeadlineArmed_ = false;
        requestDeadlineTimer_ = 0;
    }
    ++requestGeneration_;
    status_ = HttpRequestParseStatus::kExpectMethod;
    if (requestsPool_.empty())
    {
        request_ = makeRequestForPool(new HttpRequestImpl(loop_));
    }
    else
    {
        auto req = std::move(requestsPool_.back());
        requestsPool_.pop_back();
        request_ = std::move(req);
        request_->setCreationDate(ultrantor::Date::now());
    }
}
int HttpRequestParser::parseRequest(MsgBuffer *buf)
{
    const int result = parseRequestInternal(buf);
    if (result == 0 || result == 3)
    {
        armRequestDeadline();
    }
    return result;
}

void HttpRequestParser::armRequestDeadline()
{
    if (requestDeadlineArmed_ || !loop_)
        return;
    const size_t timeout =
        HttpAppFrameworkImpl::instance().getRequestDeadlineTimeout();
    if (timeout == 0)
        return;
    const uint64_t generation = requestGeneration_;
    requestDeadlineTimer_ =
        loop_->runAfter(static_cast<double>(timeout),
                        [weakPtr = weak_from_this(), generation]() {
                            auto self = weakPtr.lock();
                            if (!self ||
                                self->requestGeneration_ != generation ||
                                !self->requestDeadlineArmed_)
                            {
                                return;
                            }
                            self->requestDeadlineArmed_ = false;
                            self->requestDeadlineTimer_ = 0;
                            LOG_WARN << "request deadline exceeded, "
                                        "force close connection";
                            if (auto conn = self->conn_.lock())
                                conn->forceClose();
                        });
    requestDeadlineArmed_ = true;
}

int HttpRequestParser::parseRequestInternal(MsgBuffer *buf)
{
    const size_t maxHeaderSectionSize = [] {
        const size_t configured =
            HttpAppFrameworkImpl::instance().getClientMaxHeaderSectionSize();
        return configured != 0 ? configured : static_cast<size_t>(64 * 1024);
    }();
    const size_t maxHeaderCount = [] {
        const size_t configured =
            HttpAppFrameworkImpl::instance().getClientMaxHeaderCount();
        return configured != 0 ? configured : static_cast<size_t>(100);
    }();
    const size_t maxBodySize =
        HttpAppFrameworkImpl::instance().getClientMaxBodySize();
    while (true)
    {
        switch (status_)
        {
            case (HttpRequestParseStatus::kExpectMethod):
            {
                auto *space = findCharRange(buf->peek(),
                                            buf->beginWrite(),
                                            ' ');
                if (space == buf->beginWrite())
                {
                    if (buf->readableBytes() > METHOD_MAX_LEN) [[unlikely]]
                    {
                        return -k400BadRequest;
                    }
                    return 0;
                }
                if (!request_->setMethod(buf->peek(), space))
                {
                    return -k405MethodNotAllowed;
                }
                status_ = HttpRequestParseStatus::kExpectRequestLine;
                buf->retrieveUntil(space + 1);
                continue;
            }
            case HttpRequestParseStatus::kExpectRequestLine:
            {
                const char *begin = buf->peek();
                const char *end = buf->beginWrite();
                const char *crlf = nullptr;
                size_t nextResume = scanResume_;
                const auto scan = scanLineForCRLF(begin,
                                                  end,
                                                  scanResume_,
                                                  crlf,
                                                  nextResume);
                if (scan == LineScanResult::kBareLf)
                    return -k400BadRequest;
                if (scan == LineScanResult::kNeedMore)
                {
                    if (buf->readableBytes() >= 64 * 1024) [[unlikely]]
                    {
                        return -k414RequestURITooLarge;
                    }
                    scanResume_ = nextResume;
                    return 0;
                }
                if (static_cast<size_t>(crlf - begin) >= 64 * 1024)
                {
                    return -k414RequestURITooLarge;
                }
                if (!processRequestLine(begin, crlf))
                {
                    return -k400BadRequest;
                }
                buf->retrieveUntil(crlf + CRLF_LEN);
                scanResume_ = 0;
                status_ = HttpRequestParseStatus::kExpectHeaders;
                continue;
            }
            case HttpRequestParseStatus::kExpectHeaders:
            {
                const char *begin = buf->peek();
                const char *end = buf->beginWrite();
                const char *crlf = nullptr;
                size_t nextResume = scanResume_;
                const auto scan = scanLineForCRLF(begin,
                                                  end,
                                                  scanResume_,
                                                  crlf,
                                                  nextResume);
                if (scan == LineScanResult::kBareLf)
                    return -k400BadRequest;
                if (scan == LineScanResult::kNeedMore)
                {
                    if (buf->readableBytes() >= 64 * 1024 ||
                        headerSectionSize_ > maxHeaderSectionSize ||
                        buf->readableBytes() >
                            maxHeaderSectionSize - headerSectionSize_)
                    {
                        return -k400BadRequest;
                    }
                    scanResume_ = nextResume;
                    return 0;
                }

                const size_t lineWithCrlf =
                    static_cast<size_t>(crlf - begin) + CRLF_LEN;
                if (static_cast<size_t>(crlf - begin) >= 64 * 1024 ||
                    headerSectionSize_ > maxHeaderSectionSize ||
                    lineWithCrlf >
                        maxHeaderSectionSize - headerSectionSize_)
                {
                    return -k400BadRequest;
                }
                const std::string_view line(buf->peek(), crlf - buf->peek());
                if (!line.empty())
                {
                    if (headerCount_ >= maxHeaderCount)
                        return -k400BadRequest;
                    if (!request_->addHeader(line))
                        return -k400BadRequest;
                    ++headerCount_;
                }
                headerSectionSize_ += lineWithCrlf;
                buf->retrieveUntil(crlf + CRLF_LEN);
                scanResume_ = 0;
                if (!line.empty())
                    continue;
                if (request_->getVersion() == Version::kHttp11 &&
                    request_->findHeaderView("host").empty())
                {
                    return -k400BadRequest;
                }
                // Absolute-form cross-check: the retained authority must
                // agree with the Host header (case-insensitive,
                // port-tolerant). A mismatch is host-confusion (or a
                // broken proxy chain): reject instead of routing by path
                // while ignoring the authority the client addressed.
                // With no Host header there is nothing to conflict
                // with (HTTP/1.0 absolute-form), so it is allowed.
                const std::string &authority =
                    request_->absoluteFormAuthority();
                if (!authority.empty())
                {
                    const std::string_view host =
                        request_->findHeaderView("host");
                    if (!host.empty() && !authorityMatchesHost(authority, host))
                    {
                        return -k400BadRequest;
                    }
                }
                auto len = request_->findHeaderView("content-length");
                auto encode = request_->findHeaderView("transfer-encoding");
                if (!len.empty() && !encode.empty())
                {
                    return -k400BadRequest;
                }
                if (!len.empty())
                {
                    size_t contentLength = 0;
                    if (!parseContentLength(len, contentLength))
                    {
                        return -k400BadRequest;
                    }
                    remainContentLength_ = contentLength;
                    request_->contentLengthHeaderValue_ = remainContentLength_;
                    if (remainContentLength_ == 0)
                    {
                        status_ = HttpRequestParseStatus::kGotAll;
                    }
                    else
                    {
                        status_ = HttpRequestParseStatus::kExpectBody;
                    }
                }
                else
                {
                    if (encode.empty())
                    {
                        status_ = HttpRequestParseStatus::kGotAll;
                    }
                    else if (drogon::utils::ci_equals(encode, "chunked"))
                    {
                        status_ = HttpRequestParseStatus::kExpectChunkLen;
                    }
                    else
                    {
                        return -k501NotImplemented;
                    }
                }
                if (remainContentLength_ > maxBodySize)
                {
                    return -k413RequestEntityTooLarge;
                }
                auto &expect = request_->expect();
                constexpr std::string_view kContinue{"100-continue"};
                if (std::equal(expect.begin(),
                               expect.end(),
                               kContinue.begin(),
                               kContinue.end(),
                               [](char a, char b) {
                                   return tolower(static_cast<unsigned char>(
                                              a)) == b;
                               }) &&
                    request_->getVersion() >= Version::kHttp11)
                {
                    if (remainContentLength_ != 0 ||
                        status_ == HttpRequestParseStatus::kExpectChunkLen)
                    {
                        auto connPtr = conn_.lock();
                        if (!connPtr)
                        {
                            return -1;
                        }
                        static constexpr char k100Http11[] =
                            "HTTP/1.1 100 Continue\r\n\r\n";
                        static constexpr char k100Http10[] =
                            "HTTP/1.0 100 Continue\r\n\r\n";
                        if (request_->getVersion() == Version::kHttp10)
                            connPtr->send(k100Http10, sizeof(k100Http10) - 1);
                        else
                            connPtr->send(k100Http11, sizeof(k100Http11) - 1);
                    }
                }
                else if (!expect.empty())
                {
                    LOG_WARN << "417ExpectationFailed for \"" << expect << "\"";
                    return -k417ExpectationFailed;
                }

                assert(status_ == HttpRequestParseStatus::kGotAll ||
                       status_ == HttpRequestParseStatus::kExpectBody ||
                       status_ == HttpRequestParseStatus::kExpectChunkLen);

                if (app().isRequestStreamEnabled())
                {
                    request_->streamStart();
                    if (status_ == HttpRequestParseStatus::kGotAll)
                    {
                        ++requestsCounter_;
                        return 2;
                    }
                    else
                    {
                        return 3;
                    }
                }
                if (remainContentLength_)
                {
                    if (!request_->reserveBodySize(remainContentLength_))
                    {
                        return -k500InternalServerError;
                    }
                }
                continue;
            }
            case HttpRequestParseStatus::kExpectBody:
            {
                size_t bytesToConsume =
                    remainContentLength_ <= buf->readableBytes()
                        ? remainContentLength_
                        : buf->readableBytes();
                if (bytesToConsume)
                {
                    if (!request_->appendToBody(buf->peek(), bytesToConsume))
                    {
                        return -k500InternalServerError;
                    }
                    buf->retrieve(bytesToConsume);
                    remainContentLength_ -= bytesToConsume;
                }

                if (remainContentLength_ == 0)
                {
                    status_ = HttpRequestParseStatus::kGotAll;
                    ++requestsCounter_;
                    return 1;
                }
                return 0;
            }
            case HttpRequestParseStatus::kExpectChunkLen:
            {
                const char *crlf = findCRLFInBuffer(buf);
                if (!crlf)
                {
                    if (buf->readableBytes() > TRUNK_LEN_MAX_LEN + CRLF_LEN)
                    {
                        return -k400BadRequest;
                    }
                    return 0;
                }
                if (static_cast<size_t>(crlf - buf->peek()) >
                    TRUNK_LEN_MAX_LEN)
                {
                    return -k400BadRequest;
                }
                if (!parseChunkSizeLine(
                        std::string_view(
                            buf->peek(),
                            static_cast<size_t>(crlf - buf->peek())),
                        currentChunkLength_))
                {
                    return -k400BadRequest;
                }
                if (currentChunkLength_ >
                    (std::numeric_limits<size_t>::max)() - 2)
                {
                    return -k400BadRequest;
                }
                if (currentChunkLength_ != 0)
                {
                    if (remainContentLength_ > maxBodySize ||
                        currentChunkLength_ > maxBodySize - remainContentLength_)
                    {
                        return -k413RequestEntityTooLarge;
                    }
                    status_ = HttpRequestParseStatus::kExpectChunkBody;
                }
                else
                {
                    status_ = HttpRequestParseStatus::kExpectTrailers;
                }
                buf->retrieveUntil(crlf + CRLF_LEN);
                continue;
            }
            case HttpRequestParseStatus::kExpectChunkBody:
            {
                if (buf->readableBytes() < (currentChunkLength_ + CRLF_LEN))
                {
                    return 0;
                }
                if (*(buf->peek() + currentChunkLength_) != '\r' ||
                    *(buf->peek() + currentChunkLength_ + 1) != '\n')
                {
                    return -k400BadRequest;
                }
                if (!request_->appendToBody(buf->peek(),
                                            currentChunkLength_))
                {
                    return -k500InternalServerError;
                }
                buf->retrieve(currentChunkLength_ + CRLF_LEN);
                remainContentLength_ += currentChunkLength_;
                currentChunkLength_ = 0;
                status_ = HttpRequestParseStatus::kExpectChunkLen;
                continue;
            }
            case HttpRequestParseStatus::kExpectTrailers:
            {
                const char *begin = buf->peek();
                const char *end = buf->beginWrite();
                const char *crlf = nullptr;
                size_t nextResume = scanResume_;
                const auto scan = scanLineForCRLF(begin,
                                                  end,
                                                  scanResume_,
                                                  crlf,
                                                  nextResume);
                if (scan == LineScanResult::kBareLf)
                    return -k400BadRequest;
                if (scan == LineScanResult::kNeedMore)
                {
                    if (buf->readableBytes() >= 64 * 1024 ||
                        headerSectionSize_ > maxHeaderSectionSize ||
                        buf->readableBytes() >
                            maxHeaderSectionSize - headerSectionSize_)
                    {
                        return -k400BadRequest;
                    }
                    scanResume_ = nextResume;
                    return 0;
                }
                const size_t lineWithCrlf =
                    static_cast<size_t>(crlf - begin) + CRLF_LEN;
                if (lineWithCrlf > 64 * 1024 ||
                    headerSectionSize_ > maxHeaderSectionSize ||
                    lineWithCrlf > maxHeaderSectionSize - headerSectionSize_)
                {
                    return -k400BadRequest;
                }
                const std::string_view line(buf->peek(),
                                            crlf - buf->peek());
                headerSectionSize_ += lineWithCrlf;
                buf->retrieveUntil(crlf + CRLF_LEN);
                scanResume_ = 0;
                if (!line.empty())
                {
                    if (headerCount_ >= maxHeaderCount ||
                        !isValidTrailerLine(line))
                    {
                        return -k400BadRequest;
                    }
                    ++headerCount_;
                    continue;
                }

                if (!request_->isStreamMode())
                {
                    request_->setContentLengthHeaderView(
                        request_->realContentLength());
                    request_->removeHeaderView("transfer-encoding");
                }
                status_ = HttpRequestParseStatus::kGotAll;
                ++requestsCounter_;
                return 1;
            }
            case HttpRequestParseStatus::kGotAll:
            {
                ++requestsCounter_;
                return 1;
            }
        }
    }
    return -1;
}

uint64_t HttpRequestParser::pushRequestToPipelining(const HttpRequestPtr &req,
                                                    bool isHeadMethod)
{
    assert(loop_->isInLoopThread());
    const uint64_t seq =
        pipeliningBase_ + static_cast<uint64_t>(requestPipelining_.size());
    requestPipelining_.push_back({req, {nullptr, isHeadMethod}});
    return seq;
}
bool HttpRequestParser::pushResponseToPipeliningAt(uint64_t seq,
                                                   const HttpRequestPtr &req,
                                                   HttpResponsePtr resp)
{
    assert(loop_->isInLoopThread());
    if (seq >= pipeliningBase_)
    {
        const size_t idx =
            static_cast<size_t>(seq - pipeliningBase_);
        if (idx < requestPipelining_.size() &&
            requestPipelining_[idx].first == req)
        {
            requestPipelining_[idx].second.first = std::move(resp);
            return idx == 0;
        }
    }
    return pushResponseToPipelining(req, std::move(resp));
}
bool HttpRequestParser::pushResponseToPipelining(const HttpRequestPtr &req,
                                                 HttpResponsePtr resp)
{
    assert(loop_->isInLoopThread());
    for (size_t i = 0; i != requestPipelining_.size(); ++i)
    {
        if (requestPipelining_[i].first == req)
        {
            requestPipelining_[i].second.first = std::move(resp);
            return i == 0;
        }
    }
    assert(false);
    return false;
}

void HttpRequestParser::popReadyResponses(
    std::vector<std::pair<HttpResponsePtr, bool>> &buffer)
{
    while (!requestPipelining_.empty() &&
           requestPipelining_.front().second.first)
    {
        buffer.push_back(std::move(requestPipelining_.front().second));
        requestPipelining_.pop_front();
        ++pipeliningBase_;
    }
}
