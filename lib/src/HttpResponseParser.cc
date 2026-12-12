#include "HttpResponseParser.h"
#include "HttpResponseImpl.h"
#include "HttpUtils.h"
#include <trantor/utils/Logger.h>
#include <trantor/utils/MsgBuffer.h>
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <limits>
#include <string_view>

using namespace trantor;
using namespace drogon;

static bool lastTransferCodingIsChunked(const std::string &value)
{
    const auto lastEnd = value.find_last_not_of(" \t");
    if (lastEnd == std::string::npos)
        return false;
    const auto comma = value.rfind(',', lastEnd);
    auto begin = (comma == std::string::npos) ? 0 : comma + 1;
    while (begin <= lastEnd && (value[begin] == ' ' || value[begin] == '\t'))
        ++begin;
    std::string coding(value, begin, lastEnd - begin + 1);
    const auto semicolon = coding.find(';');
    if (semicolon != std::string::npos)
        coding.resize(semicolon);
    while (!coding.empty() && (coding.back() == ' ' || coding.back() == '\t'))
        coding.pop_back();
    std::transform(coding.begin(),
                   coding.end(),
                   coding.begin(),
                   [](unsigned char c) { return tolower(c); });
    return coding == "chunked";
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

HttpResponseParser::HttpResponseParser(const trantor::TcpConnectionPtr &connPtr)
    : status_(HttpResponseParseStatus::kExpectResponseLine),
      responsePtr_(new HttpResponseImpl),
      conn_(connPtr)
{
}

bool HttpResponseParser::processResponseLine(const char *begin, const char *end)
{
    std::string_view remain(begin, static_cast<size_t>(end - begin));
    const auto versionEnd = remain.find(' ');
    if (versionEnd == std::string_view::npos)
        return false;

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
            const char *crlf = buf->findCRLF();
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
            const char *crlf = buf->findCRLF();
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
                        std::string upgradeValue =
                            responsePtr_->getHeaderBy("upgrade");
                        std::transform(upgradeValue.begin(),
                                       upgradeValue.end(),
                                       upgradeValue.begin(),
                                       [](unsigned char c) {
                                           return tolower(c);
                                       });
                        if (upgradeValue == "websocket")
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
            const char *crlf = buf->findCRLF();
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
            if (buf->readableBytes() >= (currentChunkLength_ + 2))
            {
                if (*(buf->peek() + currentChunkLength_) == '\r' &&
                    *(buf->peek() + currentChunkLength_ + 1) == '\n')
                {
                    if (!responsePtr_->bodyPtr_)
                    {
                        responsePtr_->bodyPtr_ =
                            std::make_shared<HttpMessageStringBody>();
                    }
                    if (!appendBody(buf->peek(), currentChunkLength_))
                        return false;
                    buf->retrieve(currentChunkLength_ + 2);
                    currentChunkLength_ = 0;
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
            const char *crlf = buf->findCRLF();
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
