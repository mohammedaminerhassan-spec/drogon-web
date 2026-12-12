#pragma once

#include <trantor/net/TcpConnection.h>
#include <trantor/utils/MsgBuffer.h>
#include <cstddef>
#include <memory>

namespace drogon
{
// Per-connection HTTP/2 server session (one nghttp2_session_server per
// TcpConnection). Created by HttpServer when the connection is classified as
// HTTP/2 (cleartext client preface, or TLS ALPN result "h2") and the
// framework-wide HttpAppFramework::setHttp2Enabled(true) switch is on.
//
// Threading contract: every method must be called on the connection IO loop
// thread (the same thread that runs HttpServer::onMessage). Asynchronous
// handler completions are marshalled back to that loop inside this class.
//
// The full implementation is compiled only when USE_HTTP2 is defined (the
// build links libnghttp2); otherwise create() returns nullptr and the caller
// keeps the connection on the HTTP/1.1 path. The header intentionally does
// not include <nghttp2/nghttp2.h> so HttpServer.h consumers stay clean.
class Http2Session : public std::enable_shared_from_this<Http2Session>
{
  public:
    // Returns nullptr when HTTP/2 support is not compiled in or when the
    // nghttp2 session cannot be created (logged). On success the session has
    // already queued its server SETTINGS frame.
    static std::shared_ptr<Http2Session> create(
        const trantor::TcpConnectionPtr &conn);

    ~Http2Session();

    // Feed received bytes (already decrypted by Trantor for TLS connections)
    // to nghttp2. Consumes from buf. Must run on the connection loop.
    void onMessage(trantor::MsgBuffer *buf);

    // The TcpConnection is going away: no further frames are written, all
    // per-stream state is dropped. Must run on the connection loop.
    void onDisconnect();

    // Defined in Http2Server.cc; nghttp2-facing callbacks there need the
    // type name. This header is not installed, so exposure is harmless.
    struct Impl;

    // Public only so std::make_shared works inside create() under C++20
    // access checking; use create() instead of constructing directly.
    Http2Session() = default;

  private:
    std::shared_ptr<Impl> impl_;
};

// Result of probing the head of a fresh connection for the HTTP/2 client
// preface ("PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n", 24 bytes, RFC 9113 sec. 3.5).
enum class Http2ProbeResult
{
    kNotHttp2,    // diverges from the preface: this is HTTP/1.x
    kHttp2,       // full preface present
    kNeedMoreData // strict prefix of the preface so far: wait for more bytes
};

// Pure byte comparison; safe for len < 24 (split preface across TCP packets)
// and for len == 0 (returns kNeedMoreData).
inline Http2ProbeResult probeClientPreface(const char *data, size_t len)
{
    static constexpr char kMagic[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static constexpr size_t kMagicLen = 24;
    if (data == nullptr || len == 0)
    {
        return Http2ProbeResult::kNeedMoreData;
    }
    const size_t n = len < kMagicLen ? len : kMagicLen;
    for (size_t i = 0; i < n; ++i)
    {
        if (data[i] != kMagic[i])
        {
            return Http2ProbeResult::kNotHttp2;
        }
    }
    return len >= kMagicLen ? Http2ProbeResult::kHttp2
                            : Http2ProbeResult::kNeedMoreData;
}

}  // namespace drogon
