#pragma once

// ---------------------------------------------------------------------------
// ultrantor::http3::Http3Client - HTTP/3 (QUIC) client engine (RFC 9114)
// built directly on ngtcp2 + nghttp3 + GnuTLS. One QUIC connection to the
// address given at create() time, driven by a UDP socket on the given event
// loop; all ngtcp2/nghttp3 state stays on that loop thread.
//
//  * connect() starts the QUIC handshake (UDP socket + TLS 1.3 with ALPN
//    "h3"). It is idempotent: calling it while connecting or connected is
//    a no-op. sendRequest() connects implicitly when needed, so connect()
//    is only required to start the handshake eagerly.
//  * sendRequest() may be called from any thread and hops to the loop.
//    Requests submitted before the handshake completes are queued in
//    submission order and flushed once the HTTP/3 control/QPACK streams are
//    bound; at most kMaxClientStreams (16) requests are in flight at once,
//    the rest wait in the queue. A failed/torn-down connection is discarded
//    and the next sendRequest()/connect() starts a fresh one (unless the
//    client itself is being destroyed). When no request is pending or in
//    flight the connection is idle-closed after 30 s.
//  * Per-request timeouts come from HttpClientRequest::timeoutSeconds,
//    armed at sendRequest() time (queueing included) via loop timers;
//    <= 0 disables the timer. On expiry the stream is closed and the
//    callback fires with kTimeout. HttpClientRequest::keepAlive has no
//    HTTP/3 wire equivalent and is ignored.
//  * HttpParserLimits bound each response header block (maxHeaderBytes /
//    maxHeadersCount) and the body (maxBodyBytes; 0 allows no body bytes).
//    Interim 1xx header blocks are consumed (capped at 8 per stream) and
//    never delivered. HEAD / 204 / 304 bodies are discarded, as HTTP
//    requires, and a Content-Length mismatch is a parse error.
//  * Responses are assembled per stream and the callback fires exactly
//    once, at END_STREAM, on the loop thread, mirroring
//    http::HttpClientCallback: kOk carries an http::HttpResponseView that
//    is valid only for the duration of the call (copy anything that must
//    outlive it); every other enumerator delivers a nullptr view.
//      kConnectionFailed - socket/TLS/QUIC setup or submit failure, or the
//                          engine was compiled without USE_HTTP3.
//      kDisconnected     - connection torn down, peer closed/reset the
//                          stream, or a GOAWAY refused the request.
//      kTimeout          - per-request deadline expired.
//      kParseError       - malformed response (bad/missing :status,
//                          header/body limits exceeded, bad or mismatched
//                          Content-Length, control characters in fields).
//  * TLS is always used for the QUIC handshake (RFC 9000 mandates TLS 1.3);
//    useTls only selects the :scheme pseudo header ("https" vs "http").
//    Peer certificates are verified against the CA file given to
//    setTlsCredentials(), or the system trust store when none is given.
//    The certificate/key files, when both are set, are presented as a
//    client certificate. The SNI/verification host is the request host of
//    the first queued request when available, else the peer IP literal.
//  * Threading: all ngtcp2/nghttp3 state is loop-thread only. Destroying
//    the client hops its teardown to the loop; if destruction happens
//    inside a response callback (i.e. inside ngtcp2 read processing) the
//    teardown is deferred until the outermost library call returns.
//  * Linux only, and only when compiled with USE_HTTP3. Without the macro
//    the client degrades to a no-op: connect() logs a warning once and
//    sendRequest() fails immediately with kConnectionFailed.
// ---------------------------------------------------------------------------

#include <ultrantor/exports.h>
#include <ultrantor/http/HttpClient.h>
#include <ultrantor/http/HttpParser.h>
#include <ultrantor/net/InetAddress.h>
#include <ultrantor/utils/NonCopyable.h>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace ultrantor
{

class EventLoop;

namespace http3
{

// Client-side completion errors. Distinct from http::ClientError (the
// HTTP/1.1 client in ultrantor::http) but with matching semantics and
// values (mirroring http2::ClientError).
enum class ClientError : std::uint8_t
{
    kOk = 0,
    kConnectionFailed,
    kDisconnected,
    kTimeout,
    kParseError
};

class ULTRANTOR_EXPORT Http3Client
    : public NonCopyable,
      public std::enable_shared_from_this<Http3Client>
{
  public:
    using ResponseCallback =
        std::function<void(ClientError, const http::HttpResponseView *)>;

    // The client is bound to one peer address for its lifetime (like
    // http::HttpClient). useTls selects the :scheme pseudo header; the
    // QUIC handshake itself always runs TLS 1.3 (see header notes).
    static std::shared_ptr<Http3Client> create(EventLoop *loop,
                                               const InetAddress &serverAddr,
                                               bool useTls = true);

    ~Http3Client();

    // Start the QUIC handshake now (hops to the loop thread when called
    // from elsewhere). No-op while connecting/connected.
    void connect();

    // Queue one request for submission once the connection is bound.
    // May be called from any thread; the callback fires exactly once, on
    // the loop thread (with the exception of a null event loop, where it
    // fires synchronously on the caller's thread).
    void sendRequest(http::HttpClientRequest req, ResponseCallback cb);

    void setParserLimits(const http::HttpParserLimits &limits);

    // GnuTLS client credentials (PEM): caFile is the trust anchor to
    // verify the peer against (empty = system trust store); certFile/
    // keyFile are an optional client certificate (both or neither).
    // Normally set before connect(); on a live client they apply to the
    // next connection establishment only.
    void setTlsCredentials(std::string certFile,
                           std::string keyFile,
                           std::string caFile = {});

    // Defined in Http3Client.cc; declared here (still incomplete for
    // consumers) so the connection structs in the .cc can name it.
    struct Impl;

  private:
    explicit Http3Client(std::shared_ptr<Impl> impl);
    std::shared_ptr<Impl> impl_;
};

} // namespace http3
} // namespace ultrantor
