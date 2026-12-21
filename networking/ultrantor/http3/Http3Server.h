#pragma once

// ---------------------------------------------------------------------------
// ultrantor::http3::Http3Server - HTTP/3 (QUIC) server engine (RFC 9114)
// built directly on ngtcp2 + nghttp3 + GnuTLS. A single UDP socket on the
// given event loop demultiplexes every QUIC connection by connection ID;
// all ngtcp2/nghttp3 state stays on that loop thread and UDP reads/writes
// are driven by a Channel registered on the loop.
//
//  * Requests are assembled per stream (pseudo headers, regular headers,
//    DATA body) and handed to the RequestHandler once END_STREAM arrives.
//    The handler receives the same HttpRequestView/HttpResponseWriter pair
//    as the HTTP/1.1 and HTTP/2 bindings: the view is valid for the
//    duration of the call (copy anything needed), the writer may be
//    completed later from any thread - its completion hook hops back to
//    the loop and turns the serialized HTTP/1.1-shaped response into
//    HTTP/3 HEADERS + DATA on the right stream.
//  * HttpParserLimits bound the header block (maxHeaderBytes /
//    maxHeadersCount) and the body (maxBodyBytes) of every stream.
//  * TLS is GnuTLS server credentials over PEM cert/key files, loaded in
//    start() (or immediately when enableTls() is called on a started
//    server). Without credentials every handshake is rejected.
//  * Threading: start()/stop() and all connection state are loop-affine.
//    Call stop() on the same event loop that owns the server; destroying
//    a started server off its loop thread cannot run the loop-affine
//    teardown safely.
//  * Linux only, and only when compiled with USE_HTTP3. Without the macro
//    the class degrades to a no-op whose start() logs a warning once.
// ---------------------------------------------------------------------------

#include <ultrantor/exports.h>
#include <ultrantor/http/HttpParser.h>
#include <ultrantor/http/HttpServer.h>
#include <ultrantor/net/InetAddress.h>
#include <ultrantor/utils/NonCopyable.h>
#include <functional>
#include <memory>
#include <string>

namespace ultrantor
{

class EventLoop;

namespace http3
{

class ULTRANTOR_EXPORT Http3Server : public NonCopyable
{
  public:
    // Same contract as http::HttpServer::AsyncHttpHandler minus the TCP
    // connection: the writer owns the response and may be completed later,
    // possibly from another thread.
    using RequestHandler = std::function<void(
        const http::HttpRequestView &,
        std::shared_ptr<http::HttpResponseWriter>)>;

    Http3Server(EventLoop *loop, const InetAddress &listenAddr,
                std::string name);
    ~Http3Server();

    void start();
    void stop();

    void setHandler(RequestHandler handler);
    void setParserLimits(const http::HttpParserLimits &limits);

    // GnuTLS server credentials (PEM cert/key). Normally set before
    // start(); on a started server the credentials are (re)loaded in
    // place and apply to new handshakes.
    void enableTls(std::string certFile, std::string keyFile);

    const InetAddress &address() const;

    // Defined in Http3Server.cc; declared here (still incomplete for
    // consumers) so the connection structs in the .cc can name it.
    struct Impl;

  private:
    std::shared_ptr<Impl> impl_;
};

} // namespace http3
} // namespace ultrantor
