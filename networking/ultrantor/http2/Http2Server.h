#pragma once

// ---------------------------------------------------------------------------
// ultrantor::http2::Http2ServerSession - HTTP/2 server engine (RFC 9113)
// built directly on libnghttp2. One session per TcpConnection, driven from
// the connection's event loop:
//
//  * onMessage() feeds the raw TCP byte stream (starting with the client
//    connection preface) into nghttp2 and drains whatever frames nghttp2
//    wants to write back through conn->send().
//  * Requests are assembled per stream (pseudo headers, regular headers,
//    DATA body) and handed to the RequestHandler once END_STREAM arrives.
//    The handler receives the same HttpRequestView/HttpResponseWriter pair
//    as the HTTP/1.1 binding: the view is valid for the duration of the
//    call (copy anything needed), the writer may be completed later from
//    any thread - its completion hook hops back to the connection loop and
//    turns the serialized HTTP/1.1-shaped response into HTTP/2 HEADERS +
//    DATA frames on the right stream.
//  * HttpParserLimits bound the header block (maxHeaderBytes /
//    maxHeadersCount) and the body (maxBodyBytes) of every stream.
//  * onDisconnect() tears the nghttp2 session down (after a best-effort
//    GOAWAY) and drops all per-stream state.
//
// looksLikeHttp2Preface() lets the server binding sniff the client preface
// before committing a connection to this engine.
// ---------------------------------------------------------------------------

#include <ultrantor/exports.h>
#include <ultrantor/http/HttpParser.h>
#include <ultrantor/http/HttpServer.h>
#include <ultrantor/net/TcpConnection.h>
#include <ultrantor/utils/MsgBuffer.h>
#include <cstddef>
#include <functional>
#include <memory>

namespace ultrantor
{
namespace http2
{

class ULTRANTOR_EXPORT Http2ServerSession
    : public std::enable_shared_from_this<Http2ServerSession>
{
  public:
    // Same contract as http::HttpServer::AsyncHttpHandler: the writer owns
    // the response and may be completed later, possibly from another
    // thread. conn is the connection the stream belongs to.
    using RequestHandler = std::function<void(
        const http::HttpRequestView &,
        std::shared_ptr<http::HttpResponseWriter>,
        const TcpConnectionPtr &conn)>;

    // Returns nullptr when the nghttp2 session cannot be created (or when
    // the engine was compiled without USE_HTTP2). The session is driven by
    // the caller: wire onMessage()/onDisconnect() into the connection.
    static std::shared_ptr<Http2ServerSession> create(
        const TcpConnectionPtr &conn,
        RequestHandler handler,
        const http::HttpParserLimits &limits = {});

    ~Http2ServerSession();

    // Feed received bytes (client preface included). Loop thread only.
    void onMessage(MsgBuffer *buf);

    // Connection is gone: flush a best-effort GOAWAY if the transport is
    // still writable, then release the nghttp2 session and all streams.
    void onDisconnect();

    // True while the bytes seen so far are a prefix of the HTTP/2 client
    // connection preface (including the complete preface). False on the
    // first mismatching byte, so callers can sniff incrementally; an empty
    // input is the empty prefix and returns true.
    static bool looksLikeHttp2Preface(const char *data, std::size_t len);

  private:
    Http2ServerSession() = default;

    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace http2
} // namespace ultrantor
