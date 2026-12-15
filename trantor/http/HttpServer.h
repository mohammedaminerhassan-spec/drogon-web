#pragma once

#include <trantor/exports.h>
#include <trantor/http/HttpParser.h>
#include <trantor/net/TcpServer.h>
#include <trantor/utils/MsgBuffer.h>
#include <trantor/utils/NonCopyable.h>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace trantor
{
namespace http
{

class TRANTOR_EXPORT HttpResponseWriter : NonCopyable
{
  public:
    explicit HttpResponseWriter(MsgBuffer &outBuf, bool keepAlive) noexcept
        : outBuf_(outBuf), keepAlive_(keepAlive)
    {
    }

    void writeStatus(int statusCode, std::string_view reason = {});
    void addHeader(std::string_view name, std::string_view value);
    void send(std::string_view body);
    void send(int statusCode,
              std::string_view contentType,
              std::string_view body);
    void sendJson(std::string_view jsonBody, int statusCode = 200);
    void sendText(std::string_view textBody, int statusCode = 200);
    void sendEmpty(int statusCode = 204);

    bool sent() const noexcept
    {
        return sent_;
    }

    bool keepAlive() const noexcept
    {
        return keepAlive_;
    }

    void setKeepAlive(bool ka) noexcept
    {
        keepAlive_ = ka;
    }

  private:
    void ensureStatusWritten(int defaultCode);

    MsgBuffer &outBuf_;
    bool keepAlive_{true};
    bool statusWritten_{false};
    bool sent_{false};
};

/**
 * @brief Ultra-fast, zero-allocation Shared-Nothing HTTP/1.1 Server
 *        built on Ultrantor's per-loop SO_REUSEPORT TcpServer.
 */
class TRANTOR_EXPORT HttpServer : NonCopyable
{
  public:
    using HttpHandler =
        std::function<void(const HttpRequestView &, HttpResponseWriter &)>;

    HttpServer(EventLoop *loop,
               const InetAddress &listenAddr,
               std::string name,
               bool reUseAddr = true,
               bool reUsePort = true);

    void setIoLoopNum(std::size_t num);
    void setThreadPerCoreAffinity(bool enable);
    void setReusePortAcceptors(bool enable);
    void setZeroCopyEnabled(bool enable);
    void setIdleTimeout(std::size_t seconds);
    void setParserLimits(HttpParserLimits limits);
    void enableSSL(TLSPolicyPtr policy);

    void setHandler(HttpHandler handler)
    {
        handler_ = std::move(handler);
    }

    void start();
    void stop();

    const InetAddress &address() const
    {
        return tcpServer_.address();
    }

  private:
    struct ConnContext
    {
        explicit ConnContext(HttpParserLimits limits)
            : parser(limits), outBuf(8192)
        {
        }
        HttpRequestParser parser;
        MsgBuffer outBuf;
    };

    void onConnection(const TcpConnectionPtr &conn);
    void onMessage(const TcpConnectionPtr &conn, MsgBuffer *buf);

    TcpServer tcpServer_;
    HttpHandler handler_;
    HttpParserLimits limits_;
};

}  // namespace http
}  // namespace trantor
