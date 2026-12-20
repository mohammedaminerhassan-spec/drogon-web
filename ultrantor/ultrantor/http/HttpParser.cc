#include <ultrantor/http/HttpParser.h>
#include <algorithm>
#include <charconv>
#include <cstring>
#include <limits>

namespace ultrantor
{
namespace http
{
namespace
{

constexpr std::array<bool, 256> makeTcharTable() noexcept
{
    std::array<bool, 256> t{};
    for (unsigned char c = '0'; c <= '9'; ++c)
        t[c] = true;
    for (unsigned char c = 'A'; c <= 'Z'; ++c)
        t[c] = true;
    for (unsigned char c = 'a'; c <= 'z'; ++c)
        t[c] = true;
    const char extra[] = "!#$%&'*+-.^_`|~";
    for (char c : extra)
        t[static_cast<unsigned char>(c)] = true;
    return t;
}

constexpr auto kTcharTable = makeTcharTable();

inline bool isTchar(unsigned char c) noexcept
{
    return kTcharTable[c];
}

inline bool isValidHeaderName(std::string_view name) noexcept
{
    if (name.empty())
        return false;
    for (unsigned char c : name)
    {
        if (!isTchar(c))
            return false;
    }
    return true;
}

inline bool hasZeroByte64(std::uint64_t v) noexcept
{
    constexpr std::uint64_t kOnes = 0x0101010101010101ULL;
    constexpr std::uint64_t kHigh = 0x8080808080808080ULL;
    return ((v - kOnes) & ~v & kHigh) != 0;
}

inline bool isValidHeaderValue(std::string_view val) noexcept
{
    const char *p = val.data();
    const std::size_t n = val.size();
    std::size_t i = 0;
    constexpr std::uint64_t kCrMask = 0x0D0D0D0D0D0D0D0DULL;
    constexpr std::uint64_t kLfMask = 0x0A0A0A0A0A0A0A0AULL;
    while (i + 8 <= n)
    {
        std::uint64_t w = 0;
        std::memcpy(&w, p + i, 8);
        if (hasZeroByte64(w) || hasZeroByte64(w ^ kCrMask) ||
            hasZeroByte64(w ^ kLfMask))
            return false;
        i += 8;
    }
    for (; i < n; ++i)
    {
        const unsigned char c = static_cast<unsigned char>(p[i]);
        if (c == '\0' || c == '\r' || c == '\n')
            return false;
    }
    return true;
}

inline std::string_view trimOws(std::string_view sv) noexcept
{
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t'))
        sv.remove_prefix(1);
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t'))
        sv.remove_suffix(1);
    return sv;
}

inline bool parseUint64Decimal(std::string_view sv, std::size_t &out) noexcept
{
    if (sv.empty())
        return false;
    for (unsigned char c : sv)
    {
        if (c < '0' || c > '9')
            return false;
    }
    std::uint64_t val = 0;
    const char *first = sv.data();
    const char *last = first + sv.size();
    auto res = std::from_chars(first, last, val, 10);
    if (res.ec != std::errc{} || res.ptr != last)
        return false;
    if (val > static_cast<std::uint64_t>((std::numeric_limits<std::size_t>::max)()))
        return false;
    out = static_cast<std::size_t>(val);
    return true;
}

inline bool parseHexSize(std::string_view sv, std::size_t &out) noexcept
{
    if (sv.empty())
        return false;
    // Pre-validate every byte as a hex digit. std::from_chars may accept a
    // leading sign (the integral-constant grammar allows it); chunk sizes
    // must be bare hex digits to stay in lockstep with strict peers.
    for (unsigned char c : sv)
    {
        const bool isHex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                           (c >= 'A' && c <= 'F');
        if (!isHex)
            return false;
    }
    std::uint64_t val = 0;
    const char *first = sv.data();
    const char *last = first + sv.size();
    auto res = std::from_chars(first, last, val, 16);
    if (res.ec != std::errc{} || res.ptr != last)
        return false;
    if (val > static_cast<std::uint64_t>((std::numeric_limits<std::size_t>::max)()))
        return false;
    out = static_cast<std::size_t>(val);
    return true;
}

inline HttpMethod matchMethod(std::string_view m) noexcept
{
    switch (m.size())
    {
        case 3:
            if (m == "GET")
                return HttpMethod::kGet;
            if (m == "PUT")
                return HttpMethod::kPut;
            break;
        case 4:
            if (m == "POST")
                return HttpMethod::kPost;
            if (m == "HEAD")
                return HttpMethod::kHead;
            break;
        case 5:
            if (m == "PATCH")
                return HttpMethod::kPatch;
            if (m == "TRACE")
                return HttpMethod::kTrace;
            break;
        case 6:
            if (m == "DELETE")
                return HttpMethod::kDelete;
            break;
        case 7:
            if (m == "OPTIONS")
                return HttpMethod::kOptions;
            if (m == "CONNECT")
                return HttpMethod::kConnect;
            break;
        default:
            break;
    }
    return HttpMethod::kUnknown;
}

template <typename HeaderContainer>
bool parseHeadersBlock(std::string_view headerBlock,
                       HeaderContainer &out,
                       std::size_t maxHeadersCount)
{
    std::size_t pos = 0;
    bool hostSeen = false;
    bool connCloseSeen = false;
    while (pos < headerBlock.size())
    {
        const std::size_t eol = headerBlock.find("\r\n", pos);
        if (eol == std::string_view::npos)
            return false;
        const std::string_view line = headerBlock.substr(pos, eol - pos);
        pos = eol + 2;
        if (line.empty())
            continue;
        const std::size_t colon = line.find(':');
        if (colon == std::string_view::npos || colon == 0)
            return false;
        const std::string_view name = line.substr(0, colon);
        if (!isValidHeaderName(name))
            return false;
        const std::string_view value = trimOws(line.substr(colon + 1));
        if (!isValidHeaderValue(value))
            return false;

        if (!out.addHeader(name, value, maxHeadersCount))
            return false;

        switch (name.size())
        {
            case 14:
                if (iequalsAscii(name, "Content-Length"))
                {
                    std::size_t cl = 0;
                    if (!parseUint64Decimal(value, cl))
                        return false;
                    if (out.hasContentLength && out.contentLength != cl)
                        return false;
                    out.hasContentLength = true;
                    out.contentLength = cl;
                }
                break;
            case 4:
                if (iequalsAscii(name, "Host"))
                {
                    // RFC 9112 6.3: a request with more than one Host field
                    // must be rejected; accepting duplicates would create a
                    // routing differential with strict front-ends.
                    if (hostSeen)
                        return false;
                    hostSeen = true;
                }
                break;
            case 17:
                if (iequalsAscii(name, "Transfer-Encoding"))
                {
                    // Comma-separated list of transfer codings. 'chunked'
                    // must be the final coding (RFC 9112 6.3); a substring
                    // match would accept invalid values like 'xchunked' and
                    // create framing differentials, so require the last
                    // coding to be exactly 'chunked'.
                    std::size_t tpos = 0;
                    std::string_view lastCoding;
                    for (;;)
                    {
                        const std::size_t comma = value.find(',', tpos);
                        const std::size_t end =
                            (comma == std::string_view::npos)
                                ? value.size()
                                : comma;
                        lastCoding = trimOws(value.substr(tpos, end - tpos));
                        if (comma == std::string_view::npos)
                            break;
                        tpos = comma + 1;
                    }
                    if (!iequalsAscii(lastCoding, "chunked"))
                        return false;
                    out.chunked = true;
                }
                break;
            case 10:
                if (iequalsAscii(name, "Connection"))
                {
                    // Comma-separated list of connection options; any
                    // 'close' token (in any Connection header) ends
                    // keep-alive and takes precedence over 'keep-alive'.
                    std::size_t cpos = 0;
                    for (;;)
                    {
                        const std::size_t comma = value.find(',', cpos);
                        const std::size_t end =
                            (comma == std::string_view::npos)
                                ? value.size()
                                : comma;
                        const std::string_view token =
                            trimOws(value.substr(cpos, end - cpos));
                        if (iequalsAscii(token, "close"))
                        {
                            out.keepAlive = false;
                            connCloseSeen = true;
                        }
                        else if (iequalsAscii(token, "keep-alive"))
                        {
                            out.keepAlive = true;
                        }
                        if (comma == std::string_view::npos)
                            break;
                        cpos = comma + 1;
                    }
                }
                break;
            default:
                break;
        }
    }

    if (connCloseSeen)
        out.keepAlive = false;

    if (out.chunked && out.hasContentLength)
        return false;

    return true;
}

ParseStatus decodeChunkedBodyIncremental(
    std::string_view rest,
    std::size_t maxBodyBytes,
    std::size_t maxHeaderBytes,
    std::size_t maxHeadersCount,
    std::string &decodedOut,
    detail::ChunkedBodyDecodeState &state,
    std::size_t &bodyConsumed)
{
    using Phase = detail::ChunkedBodyDecodeState::Phase;
    for (;;)
    {
        switch (state.phase)
        {
            case Phase::kSizeLine:
            {
                const std::size_t crlf = rest.find("\r\n", state.rawPos);
                if (crlf == std::string_view::npos)
                {
                    if (rest.size() - state.rawPos > maxHeaderBytes)
                        return ParseStatus::kError;
                    return ParseStatus::kIncomplete;
                }
                std::string_view sizeLine =
                    rest.substr(state.rawPos, crlf - state.rawPos);
                const std::size_t semi = sizeLine.find(';');
                if (semi != std::string_view::npos)
                    sizeLine = sizeLine.substr(0, semi);
                sizeLine = trimOws(sizeLine);
                std::size_t chunkSize = 0;
                if (!parseHexSize(sizeLine, chunkSize))
                    return ParseStatus::kError;
                state.rawPos = crlf + 2;
                if (chunkSize == 0)
                {
                    state.phase = Phase::kTrailers;
                    break;
                }
                if (chunkSize > maxBodyBytes ||
                    decodedOut.size() > maxBodyBytes - chunkSize)
                    return ParseStatus::kError;
                state.chunkRemaining = chunkSize;
                state.phase = Phase::kData;
                break;
            }
            case Phase::kData:
            {
                const std::size_t available = rest.size() - state.rawPos;
                const std::size_t take =
                    (std::min)(available, state.chunkRemaining);
                if (take > 0)
                {
                    decodedOut.append(rest.data() + state.rawPos, take);
                    state.rawPos += take;
                    state.chunkRemaining -= take;
                }
                if (state.chunkRemaining != 0)
                    return ParseStatus::kIncomplete;
                state.phase = Phase::kDataCrlf;
                break;
            }
            case Phase::kDataCrlf:
            {
                if (rest.size() - state.rawPos < 2)
                    return ParseStatus::kIncomplete;
                if (rest[state.rawPos] != '\r' ||
                    rest[state.rawPos + 1] != '\n')
                    return ParseStatus::kError;
                state.rawPos += 2;
                state.phase = Phase::kSizeLine;
                break;
            }
            case Phase::kTrailers:
            {
                if (rest.size() - state.rawPos >= 2 &&
                    rest[state.rawPos] == '\r' &&
                    rest[state.rawPos + 1] == '\n')
                {
                    bodyConsumed = state.rawPos + 2;
                    state.reset();
                    return ParseStatus::kComplete;
                }
                const std::size_t endTrailers =
                    rest.find("\r\n\r\n", state.rawPos);
                if (endTrailers == std::string_view::npos)
                {
                    if (rest.size() - state.rawPos > maxHeaderBytes)
                        return ParseStatus::kError;
                    return ParseStatus::kIncomplete;
                }
                // A delivered trailer section must respect the same header
                // size and count limits as the header block; otherwise a
                // single burst of trailer lines bypasses both caps.
                if (endTrailers - state.rawPos > maxHeaderBytes)
                    return ParseStatus::kError;
                const std::string_view trailerBlock =
                    rest.substr(state.rawPos, endTrailers - state.rawPos + 2);
                std::size_t tpos = 0;
                std::size_t trailerCount = 0;
                while (tpos < trailerBlock.size())
                {
                    const std::size_t teol = trailerBlock.find("\r\n", tpos);
                    if (teol == std::string_view::npos)
                        return ParseStatus::kError;
                    const std::string_view tline =
                        trailerBlock.substr(tpos, teol - tpos);
                    tpos = teol + 2;
                    if (tline.empty())
                        continue;
                    if (++trailerCount > maxHeadersCount)
                        return ParseStatus::kError;
                    const std::size_t tcolon = tline.find(':');
                    if (tcolon == std::string_view::npos || tcolon == 0)
                        return ParseStatus::kError;
                    const std::string_view tname = tline.substr(0, tcolon);
                    const std::string_view tval =
                        trimOws(tline.substr(tcolon + 1));
                    if (!isValidHeaderName(tname) || !isValidHeaderValue(tval))
                        return ParseStatus::kError;
                    if (iequalsAscii(tname, "Content-Length") ||
                        iequalsAscii(tname, "Transfer-Encoding") ||
                        iequalsAscii(tname, "Host") ||
                        iequalsAscii(tname, "Trailer"))
                    {
                        return ParseStatus::kError;
                    }
                }
                bodyConsumed = endTrailers + 4;
                state.reset();
                return ParseStatus::kComplete;
            }
        }
    }
}

template <typename HeaderContainer>
std::string_view lookupHeader(const HeaderContainer &c,
                              std::string_view name) noexcept
{
    for (std::size_t i = 0; i < c.inlineHeaderCount; ++i)
    {
        if (iequalsAscii(c.inlineHeaders[i].name, name))
            return c.inlineHeaders[i].value;
    }
    for (const auto &h : c.extraHeaders)
    {
        if (iequalsAscii(h.name, name))
            return h.value;
    }
    return {};
}

}

bool iequalsAscii(std::string_view a, std::string_view b) noexcept
{
    if (a.size() != b.size())
        return false;
    for (std::size_t i = 0; i < a.size(); ++i)
    {
        unsigned char ca = static_cast<unsigned char>(a[i]);
        unsigned char cb = static_cast<unsigned char>(b[i]);
        if (ca >= 'A' && ca <= 'Z')
            ca = static_cast<unsigned char>(ca + 32);
        if (cb >= 'A' && cb <= 'Z')
            cb = static_cast<unsigned char>(cb + 32);
        if (ca != cb)
            return false;
    }
    return true;
}

std::string_view HttpRequestView::findHeader(
    std::string_view name) const noexcept
{
    return lookupHeader(*this, name);
}

std::string_view HttpResponseView::findHeader(
    std::string_view name) const noexcept
{
    return lookupHeader(*this, name);
}

ParseStatus HttpRequestParser::parse(const MsgBuffer &buf,
                                     HttpRequestView &out,
                                     std::size_t &consumedBytes)
{
    out.reset();
    consumedBytes = 0;
    if (chunkState_.fresh())
    {
        if (chunkDecoded_.capacity() > detail::kChunkRetainBytes)
            std::string().swap(chunkDecoded_);
        else
            chunkDecoded_.clear();
    }
    const std::string_view data(buf.peek(), buf.readableBytes());
    if (data.empty())
        return ParseStatus::kIncomplete;

    const std::size_t lineEnd = data.find("\r\n");
    if (lineEnd == std::string_view::npos)
    {
        if (data.size() > limits_.maxStartLineBytes)
            return ParseStatus::kError;
        return ParseStatus::kIncomplete;
    }
    if (lineEnd > limits_.maxStartLineBytes)
        return ParseStatus::kError;

    const std::string_view startLine = data.substr(0, lineEnd);
    if (startLine.find('\n') != std::string_view::npos ||
        startLine.find('\0') != std::string_view::npos)
        return ParseStatus::kError;

    const std::size_t sp1 = startLine.find(' ');
    if (sp1 == std::string_view::npos || sp1 == 0)
        return ParseStatus::kError;
    const std::size_t sp2 = startLine.find(' ', sp1 + 1);
    if (sp2 == std::string_view::npos || sp2 == sp1 + 1)
        return ParseStatus::kError;

    out.methodStr = startLine.substr(0, sp1);
    out.method = matchMethod(out.methodStr);
    if (out.method == HttpMethod::kUnknown)
    {
        // Extension methods are tokens (RFC 9110 4: method = token), so
        // validate against the tchar set instead of A-Z only; 'M-SEARCH'
        // and similar valid methods must not kill the connection.
        for (unsigned char c : out.methodStr)
        {
            if (!isTchar(c))
                return ParseStatus::kError;
        }
    }

    out.rawTarget = startLine.substr(sp1 + 1, sp2 - (sp1 + 1));
    const std::size_t qPos = out.rawTarget.find('?');
    if (qPos == std::string_view::npos)
    {
        out.path = out.rawTarget;
        out.query = {};
    }
    else
    {
        out.path = out.rawTarget.substr(0, qPos);
        out.query = out.rawTarget.substr(qPos + 1);
    }

    const std::string_view proto = startLine.substr(sp2 + 1);
    if (proto.size() != 8 || proto.substr(0, 5) != "HTTP/" ||
        proto[6] != '.' || proto[5] < '0' || proto[5] > '9' ||
        proto[7] < '0' || proto[7] > '9')
    {
        return ParseStatus::kError;
    }
    out.version = proto.substr(5, 3);
    bool isHttp11 = (out.version == "1.1");
    out.keepAlive = isHttp11;

    const std::size_t headersStart = lineEnd + 2;
    std::size_t headerEnd = std::string_view::npos;
    std::size_t bodyStart = 0;

    if (data.size() >= headersStart + 2 && data[headersStart] == '\r' &&
        data[headersStart + 1] == '\n')
    {
        headerEnd = headersStart;
        bodyStart = headersStart + 2;
    }
    else
    {
        const std::size_t searchLen =
            (std::min)(data.size() - headersStart, limits_.maxHeaderBytes + 4);
        const std::size_t relEnd =
            data.substr(headersStart, searchLen).find("\r\n\r\n");
        if (relEnd == std::string_view::npos)
        {
            if (data.size() - headersStart > limits_.maxHeaderBytes)
                return ParseStatus::kError;
            return ParseStatus::kIncomplete;
        }
        if (relEnd > limits_.maxHeaderBytes)
            return ParseStatus::kError;
        headerEnd = headersStart + relEnd + 2;
        bodyStart = headersStart + relEnd + 4;
    }

    const std::string_view headerBlock =
        data.substr(headersStart, headerEnd - headersStart);
    if (!parseHeadersBlock(headerBlock, out, limits_.maxHeadersCount))
    {
        return ParseStatus::kError;
    }

    if (!out.findHeader("Upgrade").empty())
        out.upgrade = true;

    if (out.chunked)
    {
        std::string_view rest = data.substr(bodyStart);
        if (chunkState_.rawPos > rest.size())
        {
            chunkState_.reset();
            chunkDecoded_.clear();
        }
        std::size_t bodyConsumed = 0;
        const ParseStatus st = decodeChunkedBodyIncremental(
            rest,
            limits_.maxBodyBytes,
            limits_.maxHeaderBytes,
            limits_.maxHeadersCount,
            chunkDecoded_,
            chunkState_,
            bodyConsumed);
        if (st == ParseStatus::kError)
        {
            chunkState_.reset();
            return st;
        }
        if (st != ParseStatus::kComplete)
            return st;
        out.body = chunkDecoded_;
        consumedBytes = bodyStart + bodyConsumed;
        return ParseStatus::kComplete;
    }

    if (out.hasContentLength)
    {
        if (out.contentLength > limits_.maxBodyBytes)
            return ParseStatus::kError;
        if (data.size() - bodyStart < out.contentLength)
            return ParseStatus::kIncomplete;
        out.body = data.substr(bodyStart, out.contentLength);
        consumedBytes = bodyStart + out.contentLength;
        return ParseStatus::kComplete;
    }

    consumedBytes = bodyStart;
    return ParseStatus::kComplete;
}

ParseStatus HttpResponseParser::parse(const MsgBuffer &buf,
                                      HttpResponseView &out,
                                      std::size_t &consumedBytes,
                                      bool headRequest)
{
    out.reset();
    consumedBytes = 0;
    if (chunkState_.fresh())
    {
        if (chunkDecoded_.capacity() > detail::kChunkRetainBytes)
            std::string().swap(chunkDecoded_);
        else
            chunkDecoded_.clear();
    }
    const std::string_view data(buf.peek(), buf.readableBytes());
    if (data.empty())
        return ParseStatus::kIncomplete;

    const std::size_t lineEnd = data.find("\r\n");
    if (lineEnd == std::string_view::npos)
    {
        if (data.size() > limits_.maxStartLineBytes)
            return ParseStatus::kError;
        return ParseStatus::kIncomplete;
    }
    if (lineEnd > limits_.maxStartLineBytes)
        return ParseStatus::kError;

    const std::string_view statusLine = data.substr(0, lineEnd);
    // Parity with the request parser: no bare LF/NUL inside the status
    // line, and both version digits must be numeric.
    if (statusLine.find('\n') != std::string_view::npos ||
        statusLine.find('\0') != std::string_view::npos)
        return ParseStatus::kError;
    if (statusLine.size() < 12 || statusLine.substr(0, 5) != "HTTP/" ||
        statusLine[5] < '0' || statusLine[5] > '9' ||
        statusLine[6] != '.' || statusLine[7] < '0' || statusLine[7] > '9' ||
        statusLine[8] != ' ')
        return ParseStatus::kError;

    out.version = statusLine.substr(5, 3);
    bool isHttp11 = (out.version == "1.1");
    out.keepAlive = isHttp11;

    std::size_t code = 0;
    if (!parseUint64Decimal(statusLine.substr(9, 3), code) || code < 100 ||
        code > 999)
        return ParseStatus::kError;
    out.statusCode = static_cast<int>(code);

    if (statusLine.size() > 12)
    {
        if (statusLine[12] != ' ')
            return ParseStatus::kError;
        out.reason = statusLine.substr(13);
    }

    const std::size_t headersStart = lineEnd + 2;
    std::size_t headerEnd = std::string_view::npos;
    std::size_t bodyStart = 0;

    if (data.size() >= headersStart + 2 && data[headersStart] == '\r' &&
        data[headersStart + 1] == '\n')
    {
        headerEnd = headersStart;
        bodyStart = headersStart + 2;
    }
    else
    {
        const std::size_t searchLen =
            (std::min)(data.size() - headersStart, limits_.maxHeaderBytes + 4);
        const std::size_t relEnd =
            data.substr(headersStart, searchLen).find("\r\n\r\n");
        if (relEnd == std::string_view::npos)
        {
            if (data.size() - headersStart > limits_.maxHeaderBytes)
                return ParseStatus::kError;
            return ParseStatus::kIncomplete;
        }
        if (relEnd > limits_.maxHeaderBytes)
            return ParseStatus::kError;
        headerEnd = headersStart + relEnd + 2;
        bodyStart = headersStart + relEnd + 4;
    }

    const std::string_view headerBlock =
        data.substr(headersStart, headerEnd - headersStart);
    if (!parseHeadersBlock(headerBlock, out, limits_.maxHeadersCount))
        return ParseStatus::kError;

    if (headRequest || (out.statusCode >= 100 && out.statusCode < 200) ||
        out.statusCode == 204 || out.statusCode == 304)
    {
        consumedBytes = bodyStart;
        return ParseStatus::kComplete;
    }

    if (out.chunked)
    {
        std::string_view rest = data.substr(bodyStart);
        if (chunkState_.rawPos > rest.size())
        {
            chunkState_.reset();
            chunkDecoded_.clear();
        }
        std::size_t bodyConsumed = 0;
        const ParseStatus st = decodeChunkedBodyIncremental(
            rest,
            limits_.maxBodyBytes,
            limits_.maxHeaderBytes,
            limits_.maxHeadersCount,
            chunkDecoded_,
            chunkState_,
            bodyConsumed);
        if (st == ParseStatus::kError)
        {
            chunkState_.reset();
            return st;
        }
        if (st != ParseStatus::kComplete)
            return st;
        out.body = chunkDecoded_;
        consumedBytes = bodyStart + bodyConsumed;
        return ParseStatus::kComplete;
    }

    if (out.hasContentLength)
    {
        if (out.contentLength > limits_.maxBodyBytes)
            return ParseStatus::kError;
        if (data.size() - bodyStart < out.contentLength)
            return ParseStatus::kIncomplete;
        out.body = data.substr(bodyStart, out.contentLength);
        consumedBytes = bodyStart + out.contentLength;
        return ParseStatus::kComplete;
    }

    consumedBytes = bodyStart;
    return ParseStatus::kComplete;
}

}
}
