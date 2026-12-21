#pragma once

// ---------------------------------------------------------------------------
// ultrantor::http is the private networking engine of drogon-web: wire
// protocols only (HTTP/1.1 parsing/serialization, routing-table matching,
// WebSocket framing). No framework features live here - routing policies,
// filters, sessions, DB and plugins are drogon-layer concerns built on top
// of the views and writers in this directory.
//
// HttpParser contract (canonical HTTP/1.1 wire parser):
//  * Incremental: feed whatever bytes are available in a MsgBuffer. The
//    parser reports kIncomplete until a whole message is present, then
//    kComplete with consumedBytes = wire length of that one message.
//    Retrieve exactly consumedBytes and parse again to drain pipelined
//    messages from the same buffer.
//  * Views are zero-copy string_views into the MsgBuffer (chunked bodies
//    are the exception: they are copied into parser-owned storage and the
//    view aliases it). All views are valid only until the buffer is
//    retrieved from / the parser is reused for the next message. Copy out
//    anything that must outlive the parse call.
//  * kError is terminal for the connection: message boundaries can no
//    longer be trusted, so close after responding (typically 400, or the
//    status implied by ParseErrorKind).
//  * 1xx responses are interim: the parser returns them as kComplete with
//    no body so both sides can loop. isInterimStatusCode() classifies
//    them; a client must consume interims and keep reading the final
//    response for the same request, a server must never treat one as a
//    completed exchange. See HttpClient::onMessage for the client loop.
//  * After a kIncomplete return, headersParsed() tells whether the
//    header block was fully parsed into the view (views still valid
//    while the buffer is retained). This is the hook a server loop uses
//    for Expect: 100-continue (send 100 once headers are in, before the
//    body arrives) or to start streaming a body.
// ---------------------------------------------------------------------------

#include <ultrantor/exports.h>
#include <ultrantor/utils/MsgBuffer.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace ultrantor
{
namespace http
{

enum class HttpMethod : std::uint8_t
{
    kGet = 0,
    kPost,
    kPut,
    kDelete,
    kHead,
    kOptions,
    kPatch,
    kConnect,
    kTrace,
    kUnknown
};

struct HttpHeaderView
{
    std::string_view name;
    std::string_view value;
};

struct HttpParserLimits
{
    std::size_t maxStartLineBytes{8192};
    std::size_t maxHeaderBytes{32768};
    std::size_t maxHeadersCount{128};
    std::size_t maxBodyBytes{16 * 1024 * 1024};

    // Additive hardening options (default off = historical behavior).
    // HTTP/1.1 requests without a Host header are rejected (RFC 9112 6.2).
    bool requireHostHttp11{false};
    // Absolute-form targets ("http://authority/path") must agree with the
    // Host header, port-insensitive (drogon server-parity check).
    bool validateAbsoluteFormHost{false};
    // Responses with neither Content-Length nor chunked framing are read
    // until EOF (response parser only, kCloseDelimited flow).
    bool allowCloseDelimitedBody{false};
    // CONNECT tunnel: a 2xx response ends header parsing and the rest of
    // the byte stream is tunnel data, not a body (response parser only).
    bool connectTunnelMode{false};
};

enum class ParseStatus : std::uint8_t
{
    kComplete = 0,
    kIncomplete,
    kError,
    // Response only, when HttpParserLimits::allowCloseDelimitedBody is
    // set: more body bytes may follow. consumedBytes covers every byte
    // handed to the parser; call finishCloseDelimited() at EOF. The
    // first kCloseDelimited return of a message carries the parsed
    // status line and headers; later returns carry body only (the view
    // is reset per call), so capture headers from the first return.
    kCloseDelimited = 3
};

// Why the last parse() returned kError, for callers that must answer with
// more than a generic 400 (drogon maps these to 400/405/413/414/431/501).
// Suggested mapping: kBadRequest->400, kMethodNotAllowed->405,
// kUriTooLong->414, kHeaderTooLarge->431 (or 400), kPayloadTooLarge->413,
// kNotImplemented->501.
enum class ParseErrorKind : std::uint8_t
{
    kNone = 0,
    kBadRequest,
    kMethodNotAllowed,
    kUriTooLong,
    kHeaderTooLarge,
    kPayloadTooLarge,
    kNotImplemented
};

// 100-199: interim responses (100 Continue, 101 Switching Protocols,
// 103 Early Hints, ...). They never carry a body and never terminate a
// request/response exchange by themselves.
inline bool isInterimStatusCode(int statusCode) noexcept
{
    return statusCode >= 100 && statusCode < 200;
}

// A (final) status a client should deliver to the application. 101 is
// interim-classified here; protocol-upgrade handling is the caller's job.
inline bool isFinalStatusCode(int statusCode) noexcept
{
    return statusCode >= 200 && statusCode <= 999;
}

// Statuses that forbid a message body regardless of framing headers:
// every 1xx, 204 No Content and 304 Not Modified (RFC 9110 6.3/15.4).
// HEAD responses additionally forbid a body; the parser's headRequest
// parameter covers that case.
inline bool statusCodeForbidsBody(int statusCode) noexcept
{
    return isInterimStatusCode(statusCode) || statusCode == 204 ||
           statusCode == 304;
}

namespace detail
{
struct ChunkedBodyDecodeState
{
    enum class Phase : std::uint8_t
    {
        kSizeLine = 0,
        kData,
        kDataCrlf,
        kTrailers
    };

    Phase phase{Phase::kSizeLine};
    std::size_t rawPos{0};
    std::size_t chunkRemaining{0};

    bool fresh() const noexcept
    {
        return phase == Phase::kSizeLine && rawPos == 0 && chunkRemaining == 0;
    }

    void reset() noexcept
    {
        phase = Phase::kSizeLine;
        rawPos = 0;
        chunkRemaining = 0;
    }
};

inline constexpr std::size_t kChunkRetainBytes = 8 * 1024;
}

struct ULTRANTOR_EXPORT HttpRequestView
{
    static constexpr std::size_t kInlineHeaders = 16;

    HttpMethod method{HttpMethod::kUnknown};
    std::string_view methodStr;
    std::string_view rawTarget;
    std::string_view path;
    std::string_view query;
    std::string_view version;
    std::array<HttpHeaderView, kInlineHeaders> inlineHeaders{};
    std::size_t inlineHeaderCount{0};
    std::vector<HttpHeaderView> extraHeaders;
    std::string_view body;
    std::size_t contentLength{0};
    bool hasContentLength{false};
    bool chunked{false};
    bool keepAlive{true};
    bool upgrade{false};

    void reset() noexcept
    {
        method = HttpMethod::kUnknown;
        methodStr = {};
        rawTarget = {};
        path = {};
        query = {};
        version = {};
        inlineHeaderCount = 0;
        extraHeaders.clear();
        body = {};
        contentLength = 0;
        hasContentLength = false;
        chunked = false;
        keepAlive = true;
        upgrade = false;
    }

    bool addHeader(std::string_view name,
                   std::string_view value,
                   std::size_t maxHeaders)
    {
        if (inlineHeaderCount + extraHeaders.size() >= maxHeaders)
        {
            return false;
        }
        if (inlineHeaderCount < kInlineHeaders)
        {
            inlineHeaders[inlineHeaderCount++] = HttpHeaderView{name, value};
        }
        else
        {
            extraHeaders.push_back(HttpHeaderView{name, value});
        }
        return true;
    }

    std::size_t headerCount() const noexcept
    {
        return inlineHeaderCount + extraHeaders.size();
    }

    std::string_view findHeader(std::string_view name) const noexcept;

    // True when a header with this name is present, even if its value is
    // empty (findHeader cannot distinguish the two).
    bool containsHeader(std::string_view name) const noexcept;

    // True when the request carries "Expect: 100-continue"
    // (case-insensitive). A server loop that must answer 100 before the
    // body arrives checks this after headersParsed() goes true.
    bool expectsContinue() const noexcept;
};

struct ULTRANTOR_EXPORT HttpResponseView
{
    static constexpr std::size_t kInlineHeaders = 16;

    int statusCode{0};
    std::string_view version;
    std::string_view reason;
    std::array<HttpHeaderView, kInlineHeaders> inlineHeaders{};
    std::size_t inlineHeaderCount{0};
    std::vector<HttpHeaderView> extraHeaders;
    std::string_view body;
    std::size_t contentLength{0};
    bool hasContentLength{false};
    bool chunked{false};
    bool keepAlive{true};
    // True on kCloseDelimited returns (and after finishCloseDelimited):
    // body was delimited by connection close, not by framing headers.
    bool closeDelimited{false};

    void reset() noexcept
    {
        statusCode = 0;
        version = {};
        reason = {};
        inlineHeaderCount = 0;
        extraHeaders.clear();
        body = {};
        contentLength = 0;
        hasContentLength = false;
        chunked = false;
        keepAlive = true;
        closeDelimited = false;
    }

    bool addHeader(std::string_view name,
                   std::string_view value,
                   std::size_t maxHeaders)
    {
        if (inlineHeaderCount + extraHeaders.size() >= maxHeaders)
        {
            return false;
        }
        if (inlineHeaderCount < kInlineHeaders)
        {
            inlineHeaders[inlineHeaderCount++] = HttpHeaderView{name, value};
        }
        else
        {
            extraHeaders.push_back(HttpHeaderView{name, value});
        }
        return true;
    }

    std::string_view findHeader(std::string_view name) const noexcept;

    bool containsHeader(std::string_view name) const noexcept;

    // True for 100-199 interim responses; see isInterimStatusCode().
    bool isInterim() const noexcept
    {
        return isInterimStatusCode(statusCode);
    }

    // True when statusCodeForbidsBody(statusCode) holds.
    bool forbidsBody() const noexcept
    {
        return statusCodeForbidsBody(statusCode);
    }
};

class ULTRANTOR_EXPORT HttpRequestParser
{
  public:
    explicit HttpRequestParser(HttpParserLimits limits = {}) noexcept
        : limits_(limits)
    {
    }

    ParseStatus parse(const MsgBuffer &buf,
                      HttpRequestView &out,
                      std::size_t &consumedBytes);

    // As above, additionally reporting why a kError occurred (kNone on
    // success). errorKind may be nullptr.
    ParseStatus parse(const MsgBuffer &buf,
                      HttpRequestView &out,
                      std::size_t &consumedBytes,
                      ParseErrorKind *errorKind);

    // True when the most recent parse() got past the header block (its
    // fields are populated in `out`) - also true on kIncomplete returns
    // where only the body is outstanding. Views stay valid while the
    // caller keeps the buffer unretrieved.
    bool headersParsed() const noexcept
    {
        return lastHeadersParsed_;
    }

    const HttpParserLimits &limits() const noexcept
    {
        return limits_;
    }

    // Streaming callbacks (optional, additive): when set, onHeaders
    // fires exactly once per message as soon as the header block is
    // validated (also on a kIncomplete return where only body bytes are
    // outstanding), and onBody fires with each newly available body
    // segment - chunked segments as they are decoded, Content-Length
    // prefixes as they arrive - with isFinal=true on the last segment
    // (an empty final segment for body-less messages). `out` views stay
    // valid during the callbacks. Callbacks must not throw. When a body
    // callback is set, the accumulated body in `out` mirrors what was
    // delivered (chunked) or views the buffer as usual (Content-Length).
    using HeadersCallback =
        std::function<void(const HttpRequestView &view)>;
    using BodyCallback =
        std::function<void(std::string_view segment, bool isFinal)>;
    void setStreamCallbacks(HeadersCallback onHeaders,
                            BodyCallback onBody)
    {
        headersCallback_ = std::move(onHeaders);
        bodyCallback_ = std::move(onBody);
    }
    void clearStreamCallbacks()
    {
        headersCallback_ = nullptr;
        bodyCallback_ = nullptr;
    }
    bool hasStreamCallbacks() const noexcept
    {
        return static_cast<bool>(headersCallback_) ||
               static_cast<bool>(bodyCallback_);
    }

    void setLimits(HttpParserLimits limits) noexcept
    {
        limits_ = limits;
    }

    void reset() noexcept
    {
        chunkState_.reset();
        if (chunkDecoded_.capacity() > detail::kChunkRetainBytes)
            std::string().swap(chunkDecoded_);
        else
            chunkDecoded_.clear();
        lastHeadersParsed_ = false;
        lastErrorKind_ = ParseErrorKind::kNone;
        headersDelivered_ = false;
        bodyDelivered_ = 0;
        bodyFinalDelivered_ = false;
    }

  private:
    HttpParserLimits limits_;
    std::string chunkDecoded_;
    detail::ChunkedBodyDecodeState chunkState_;
    bool lastHeadersParsed_{false};
    ParseErrorKind lastErrorKind_{ParseErrorKind::kNone};
    HeadersCallback headersCallback_;
    BodyCallback bodyCallback_;
    bool headersDelivered_{false};
    std::size_t bodyDelivered_{0};
    bool bodyFinalDelivered_{false};
};

class ULTRANTOR_EXPORT HttpResponseParser
{
  public:
    explicit HttpResponseParser(HttpParserLimits limits = {}) noexcept
        : limits_(limits)
    {
    }

    ParseStatus parse(const MsgBuffer &buf,
                      HttpResponseView &out,
                      std::size_t &consumedBytes,
                      bool headRequest = false);

    // As above, additionally reporting why a kError occurred.
    ParseStatus parse(const MsgBuffer &buf,
                      HttpResponseView &out,
                      std::size_t &consumedBytes,
                      bool headRequest,
                      ParseErrorKind *errorKind);

    bool headersParsed() const noexcept
    {
        return lastHeadersParsed_;
    }

    const HttpParserLimits &limits() const noexcept
    {
        return limits_;
    }

    // Close-delimited flow (allowCloseDelimitedBody): true between the
    // first kCloseDelimited return and finishCloseDelimited()/reset().
    bool closeDelimitedActive() const noexcept
    {
        return closeDelimitedActive_;
    }

    // EOF reached: publishes the accumulated body in `out` (valid until
    // the next parse/reset) and ends close-delimited mode. Returns
    // kError when no close-delimited message is active.
    ParseStatus finishCloseDelimited(HttpResponseView &out);

    void reset() noexcept
    {
        chunkState_.reset();
        if (chunkDecoded_.capacity() > detail::kChunkRetainBytes)
            std::string().swap(chunkDecoded_);
        else
            chunkDecoded_.clear();
        closeDelimitedActive_ = false;
        if (closeDecoded_.capacity() > detail::kChunkRetainBytes)
            std::string().swap(closeDecoded_);
        else
            closeDecoded_.clear();
        lastHeadersParsed_ = false;
    }

  private:
    HttpParserLimits limits_;
    std::string chunkDecoded_;
    detail::ChunkedBodyDecodeState chunkState_;
    std::string closeDecoded_;
    bool closeDelimitedActive_{false};
    bool lastHeadersParsed_{false};
    ParseErrorKind lastErrorKind_{ParseErrorKind::kNone};
};

ULTRANTOR_EXPORT bool iequalsAscii(std::string_view a,
                                 std::string_view b) noexcept;

}
}
