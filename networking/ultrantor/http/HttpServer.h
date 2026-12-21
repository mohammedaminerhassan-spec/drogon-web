#pragma once

// ultrantor::http is the private networking engine of drogon-web (wire
// protocols only). HttpResponseWriter is the canonical HTTP/1.1 response
// serializer: status line, headers, Content-Length or chunked framing,
// HEAD body suppression, and 1xx interim responses.

#include <ultrantor/exports.h>
#include <ultrantor/http/HttpParser.h>
#include <ultrantor/http/RadixRouter.h>
#include <ultrantor/net/TcpServer.h>
#include <ultrantor/utils/MsgBuffer.h>
#include <ultrantor/utils/NonCopyable.h>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ultrantor
{
namespace http
{

class ULTRANTOR_EXPORT HttpResponseWriter : NonCopyable
{
  public:
    explicit HttpResponseWriter(MsgBuffer &outBuf,
                                bool keepAlive,
                                bool includeDate = false,
                                bool deferBody = false) noexcept
        : outBuf_(outBuf),
          keepAlive_(keepAlive),
          includeDate_(includeDate),
          deferBody_(deferBody)
    {
    }

    void writeStatus(int statusCode, std::string_view reason = {});
    // Writes an interim (1xx) status line + blank line immediately,
    // without consuming the final-response state (e.g. 100 Continue
    // before the request body is read). No-op after send().
    void sendInterim(int statusCode, std::string_view reason = {});
    void addHeader(std::string_view name, std::string_view value);
    // Chunked streaming: call enableChunkedEncoding() before send(), then
    // sendChunk() any number of times, then finishChunked(). enable
    // terminates the header block (Transfer-Encoding + Connection), so
    // addHeader() must precede it. Returns false when not applicable
    // (already sent / already chunked).
    bool enableChunkedEncoding();
    bool sendChunk(std::string_view chunk);
    bool finishChunked();
    bool chunkedEncoding() const noexcept
    {
        return chunkedEncoding_;
    }
    bool chunkedFinished() const noexcept
    {
        return chunkedFinished_;
    }
    void send(std::string_view body);
    void send(int statusCode,
              std::string_view contentType,
              std::string_view body);
    void sendJson(std::string_view jsonBody, int statusCode = 200);
    void sendText(std::string_view textBody, int statusCode = 200);
    void sendEmpty(int statusCode = 204);

    // Async completion: HttpServer::setAsyncHandler hands handlers a
    // shared_ptr to this writer; completing it from any thread flushes the
    // response through the server's per-connection ordered slots.

    // Backpressure hooks into the owning connection's read side (wired
    // by HttpServer). pauseReading() stops further request bytes from
    // being delivered until resumeReading() is called.
    void setFlowControlHooks(std::function<void()> pauseHook,
                             std::function<void()> resumeHook)
    {
        pauseHook_ = std::move(pauseHook);
        resumeHook_ = std::move(resumeHook);
    }
    void pauseReading()
    {
        if (pauseHook_)
            pauseHook_();
    }
    void resumeReading()
    {
        if (resumeHook_)
            resumeHook_();
    }

    bool sent() const noexcept
    {
        return sent_;
    }

    // Async servers: fired exactly once when the response becomes complete
    // (send/finishChunked/sendEmpty/finishRaw). May run on any thread; the
    // installed hook is responsible for hopping back to the connection's
    // loop. The argument reports whether markUpgraded() was called.
    void setCompletionHook(std::function<void(bool upgraded)> hook)
    {
        onSent_ = std::move(hook);
    }

    // Protocol upgrade (e.g. WebSocket 101): after this response the
    // connection leaves HTTP parsing and its remaining bytes go to the
    // server's upgrade callback.
    void markUpgraded() noexcept
    {
        upgraded_ = true;
    }
    bool upgraded() const noexcept
    {
        return upgraded_;
    }

    // Force connection close after this response even on keep-alive
    // requests.
    void setCloseAfterConnection(bool v) noexcept
    {
        closeAfter_ = v;
    }
    bool closeAfterConnection() const noexcept
    {
        return closeAfter_;
    }

    // Answered as HTTP/1.0 (status line) instead of HTTP/1.1.
    void setHttp10(bool v) noexcept
    {
        http10_ = v;
    }

    // Raw append used by streaming adapters that frame themselves (e.g.
    // drogon's ResponseStream). Bytes land directly after anything already
    // serialized; complete with finishRaw().
    bool appendRaw(std::string_view bytes)
    {
        if (sent_)
            return false;
        outBuf_.append(bytes);
        return true;
    }
    bool finishRaw()
    {
        if (sent_)
            return false;
        sent_ = true;
        notifySent();
        return true;
    }

    // Send the already-serialized headers, then stream this file through
    // the connection's sendFile path when the slot flushes.
    void markSendFile(std::string path,
                      std::size_t offset,
                      std::size_t length)
    {
        sendfilePath_ = std::move(path);
        sendfileRange_ = {offset, length};
        hasSendfile_ = true;
    }
    bool hasSendFile() const noexcept
    {
        return hasSendfile_;
    }
    const std::string &sendFilePath() const noexcept
    {
        return sendfilePath_;
    }
    std::pair<std::size_t, std::size_t> sendFileRange() const noexcept
    {
        return sendfileRange_;
    }

    bool hasDeferredBody() const noexcept
    {
        return hasBodyView_;
    }

    std::string_view deferredBody() const noexcept
    {
        return bodyView_;
    }

    bool keepAlive() const noexcept
    {
        return keepAlive_;
    }

    void setKeepAlive(bool ka) noexcept
    {
        keepAlive_ = ka;
    }

    // HEAD responses carry Content-Length but no body bytes. HttpServer
    // sets this from the request method; standalone users may set it too.
    void setHeadMethod(bool head) noexcept
    {
        headMethod_ = head;
    }

    bool headMethod() const noexcept
    {
        return headMethod_;
    }

  private:
    void ensureStatusWritten(int defaultCode);
    void notifySent();

    MsgBuffer &outBuf_;
    std::function<void(bool upgraded)> onSent_;
    bool upgraded_{false};
    bool closeAfter_{false};
    bool http10_{false};
    bool hasSendfile_{false};
    std::string sendfilePath_;
    std::pair<std::size_t, std::size_t> sendfileRange_{0, 0};
    bool keepAlive_{true};
    bool includeDate_{false};
    bool deferBody_{false};
    bool statusWritten_{false};
    bool sent_{false};
    bool hasBodyView_{false};
    bool headMethod_{false};
    bool chunkedEncoding_{false};
    bool chunkedFinished_{false};
    std::string_view bodyView_;
    std::function<void()> pauseHook_;
    std::function<void()> resumeHook_;
};

class ULTRANTOR_EXPORT HttpServer : NonCopyable
{
  public:
    using HttpHandler =
        std::function<void(const HttpRequestView &, HttpResponseWriter &)>;

    // Async variant: the handler owns the writer and may complete the
    // response later (from any thread). Responses are flushed in request
    // order per connection. The request view is only valid for the duration
    // of the call: copy anything needed before returning.
    using AsyncHttpHandler = std::function<void(
        const HttpRequestView &,
        std::shared_ptr<HttpResponseWriter>,
        const TcpConnectionPtr &conn)>;

    using ConnectionCallback =
        std::function<void(const TcpConnectionPtr &conn)>;

    // Receives the raw byte stream of a connection whose last response
    // marked it upgraded (see HttpResponseWriter::markUpgraded).
    using UpgradeCallback =
        std::function<void(const TcpConnectionPtr &conn, MsgBuffer *buf)>;

    HttpServer(EventLoop *loop,
               const InetAddress &listenAddr,
               std::string name,
               bool reUseAddr = true,
               bool reUsePort = true);

    void setIoLoopNum(std::size_t num);
    void setThreadPerCoreAffinity(bool enable);
    void setReusePortAcceptors(bool enable);
    void setZeroCopyEnabled(bool enable);
    void setDateHeaderEnabled(bool enable) noexcept
    {
        includeDate_ = enable;
    }
    void setIdleTimeout(std::size_t seconds);
    void setParserLimits(HttpParserLimits limits);

    const HttpParserLimits &parserLimits() const noexcept
    {
        return limits_;
    }

    // Per-request deadline: a partial request not completed within this
    // many seconds force-closes the connection. 0 (default) disables.
    void setRequestTimeoutSeconds(double seconds) noexcept
    {
        requestTimeoutSec_ = seconds;
    }
    double requestTimeoutSeconds() const noexcept
    {
        return requestTimeoutSec_;
    }

    void enableSSL(TLSPolicyPtr policy);

    void setHandler(HttpHandler handler)
    {
        handler_ = std::move(handler);
    }

    // When set, every parsed request goes to this handler instead of the
    // synchronous routes/fallback handler.
    void setAsyncHandler(AsyncHttpHandler handler)
    {
        asyncHandler_ = std::move(handler);
    }

    void setUpgradeCallback(UpgradeCallback callback)
    {
        upgradeCallback_ = std::move(callback);
    }

    // Forwarders to the underlying TcpServer (framework bindings manage
    // their own loops/callbacks).
    void setIoLoops(const std::vector<EventLoop *> &ioLoops);
    void reloadSSL();
    void setAcceptCallback(TcpServer::AcceptCallback callback);
    void setTlsHandshakeTimeout(size_t timeoutSeconds);
    void setBeforeListenSockOptCallback(SockOptCallback callback);
    void setAfterAcceptSockOptCallback(SockOptCallback callback);

    // Lifecycle notifications (loop thread). The established callback
    // runs after the per-connection context is installed; the closed
    // callback runs before it is cleared.
    void setConnectionEstablishedCallback(ConnectionCallback callback)
    {
        establishedCallback_ = std::move(callback);
    }
    void setConnectionClosedCallback(ConnectionCallback callback)
    {
        closedCallback_ = std::move(callback);
    }

    void route(HttpMethod method, std::string_view path, HttpHandler handler)
    {
        router_.addRoute(method, path, std::move(handler));
    }

    void start();
    void stop();

    const InetAddress &address() const
    {
        return tcpServer_.address();
    }

  private:
    struct AsyncSlot
    {
        MsgBuffer buf;
        bool done{false};
        bool closeAfter{false};
        bool upgraded{false};
        bool hasSendfile{false};
        std::string sendfilePath;
        std::pair<std::size_t, std::size_t> sendfileRange{0, 0};
    };

    struct ConnContext
    {
        explicit ConnContext(HttpParserLimits limits)
            : parser(limits), outBuf(4096)
        {
        }
        HttpRequestParser parser;
        HttpRequestView req;
        RadixRouter::MatchResult routeMatch;
        MsgBuffer outBuf;
        // Async responses waiting to be written, in request order.
        std::deque<std::shared_ptr<AsyncSlot>> pending;
        // Recycled slots (buffers keep their capacity across requests).
        std::vector<std::shared_ptr<AsyncSlot>> slotPool;
        // Set once an upgraded response flushed: further bytes go to the
        // upgrade callback instead of the HTTP parser.
        bool upgraded{false};
        // HTTP/2 session for this connection (http2::Http2ServerSession
        // held type-erased to avoid a header cycle); null until the client
        // preface (or ALPN "h2") commits the connection to HTTP/2.
        std::shared_ptr<void> http2Session;
        bool http2Decided{false};
        // Partial-request deadline bookkeeping (setRequestTimeoutSeconds).
        ultrantor::TimerId timeoutTimer{ultrantor::InvalidTimerId};
        std::uint64_t timeoutGeneration{0};
    };

    static void flushAsyncResponses(const TcpConnectionPtr &conn,
                                    const std::shared_ptr<ConnContext> &ctx);

    static std::shared_ptr<ConnContext> acquireConnContext(
        const HttpParserLimits &limits);
    static void releaseConnContext(std::shared_ptr<ConnContext> &&ctx);

    void onConnection(const TcpConnectionPtr &conn);
    void onMessage(const TcpConnectionPtr &conn, MsgBuffer *buf);

    TcpServer tcpServer_;
    HttpHandler handler_;
    AsyncHttpHandler asyncHandler_;
    UpgradeCallback upgradeCallback_;
    RadixRouter router_;
    HttpParserLimits limits_;
    bool includeDate_{false};
    double requestTimeoutSec_{0};
    ConnectionCallback establishedCallback_;
    ConnectionCallback closedCallback_;
};

}
}
