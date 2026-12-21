#pragma once

// ---------------------------------------------------------------------------
// ultrantor::http2::Http2ClientSession - HTTP/2 client engine (RFC 9113)
// built directly on libnghttp2. One session per TcpConnection, driven from
// the connection's event loop:
//
//  * create() builds the nghttp2 client session and immediately flushes the
//    client connection preface + SETTINGS + WINDOW_UPDATE through
//    conn->send() (if the transport is not writable yet, the flush retries
//    on the first sendRequest()/onMessage()).
//  * The caller wires onMessage()/onDisconnect() into the connection (the
//    session does not install its own connection callbacks). onMessage()
//    feeds the raw TCP byte stream into nghttp2 and drains whatever frames
//    nghttp2 wants to write back through conn->send().
//  * sendRequest() submits HEADERS (:method/:scheme/:authority/:path plus
//    the caller's regular headers) and, when a body is present, DATA frames
//    from http::HttpClientRequest. Responses are assembled per stream
//    (HEADERS block + DATA body; trailers, if any, are exposed as regular
//    headers named "x-h2-trailer-<name>") and the callback fires exactly
//    once at END_STREAM with an http::HttpResponseView that is valid only
//    for the duration of the callback - copy anything that must outlive it.
//    This mirrors http::HttpClientCallback: nullptr view on any error.
//  * HttpParserLimits bound each response header block (maxHeaderBytes /
//    maxHeadersCount; interim 1xx blocks reset the counters and are capped
//    at 8 per stream), the trailer block (same limits), and the body
//    (maxBodyBytes; 0 allows no body bytes). HEAD / 204 / 304 bodies are
//    discarded, as HTTP requires.
//  * Per-request timeouts come from HttpClientRequest::timeoutSeconds
//    (<= 0 disables the timer). On expiry the stream is reset with
//    RST_STREAM(CANCEL) and the callback fires with kTimeout.
//  * There is no internal request queue: sendRequest() fails fast with
//    kConnectionFailed when the peer's SETTINGS_MAX_CONCURRENT_STREAMS
//    limit is already reached (or the submit itself fails), and with
//    kDisconnected once the session is closed, a GOAWAY was received, or
//    the transport is down. Callers that want to pace requests should
//    retry kConnectionFailed failures themselves.
//  * All entry points are loop-thread oriented: sendRequest() may be
//    called from any thread and hops to the connection loop internally,
//    onMessage()/onDisconnect() must run on the loop thread, and response
//    callbacks fire on the loop thread.
// ---------------------------------------------------------------------------

#include <ultrantor/exports.h>
#include <ultrantor/http/HttpClient.h>
#include <ultrantor/http/HttpParser.h>
#include <ultrantor/net/TcpConnection.h>
#include <ultrantor/utils/MsgBuffer.h>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>

namespace ultrantor
{
namespace http2
{

// Client-side completion errors. Distinct from http::ClientError (the
// HTTP/1.1 client in ultrantor::http) but with matching semantics:
// kOk carries a valid HttpResponseView, every other enumerator delivers a
// nullptr view.
enum class ClientError : std::uint8_t
{
    kOk = 0,
    kConnectionFailed,
    kDisconnected,
    kTimeout,
    kParseError
};

class ULTRANTOR_EXPORT Http2ClientSession
    : public std::enable_shared_from_this<Http2ClientSession>
{
  public:
    using ResponseCallback =
        std::function<void(ClientError, const http::HttpResponseView *)>;

    // Returns nullptr when the nghttp2 session cannot be created (or when
    // the engine was compiled without USE_HTTP2). conn must be an already
    // established connection; the session keeps it alive until teardown.
    // useTls selects the :scheme pseudo header ("https" instead of
    // "http"); it is also implied when conn already reports an SSL
    // connection. Leave it false for cleartext (h2c) connections.
    static std::shared_ptr<Http2ClientSession> create(
        const TcpConnectionPtr &conn,
        const http::HttpParserLimits &limits = {},
        bool useTls = false);

    ~Http2ClientSession();

    // Feed received bytes. Loop thread only.
    void onMessage(MsgBuffer *buf);

    // Connection is gone: fail every pending request with kDisconnected
    // and release the nghttp2 session. Loop thread only. Safe to call
    // reentrantly from a response callback (teardown is deferred until
    // the outermost nghttp2 call returns).
    void onDisconnect();

    // Queue one request on a new stream. May be called from any thread;
    // the callback fires exactly once, on the loop thread.
    void sendRequest(http::HttpClientRequest req, ResponseCallback cb);

  private:
    Http2ClientSession() = default;

    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace http2
} // namespace ultrantor
