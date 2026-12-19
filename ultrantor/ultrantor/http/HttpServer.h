#pragma once

#include <ultrantor/exports.h>
#include <ultrantor/http/HttpParser.h>
#include <ultrantor/http/RadixRouter.h>
#include <ultrantor/net/TcpServer.h>
#include <ultrantor/utils/MsgBuffer.h>
#include <ultrantor/utils/NonCopyable.h>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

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

  private:
    void ensureStatusWritten(int defaultCode);

    MsgBuffer &outBuf_;
    bool keepAlive_{true};
    bool includeDate_{false};
    bool deferBody_{false};
    bool statusWritten_{false};
    bool sent_{false};
    bool hasBodyView_{false};
    std::string_view bodyView_;
};

class ULTRANTOR_EXPORT HttpServer : NonCopyable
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
    void setDateHeaderEnabled(bool enable) noexcept
    {
        includeDate_ = enable;
    }
    void setIdleTimeout(std::size_t seconds);
    void setParserLimits(HttpParserLimits limits);
    void enableSSL(TLSPolicyPtr policy);

    void setHandler(HttpHandler handler)
    {
        handler_ = std::move(handler);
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
    struct ConnContext
    {
        explicit ConnContext(HttpParserLimits limits)
            : parser(limits), outBuf(16384)
        {
        }
        HttpRequestParser parser;
        HttpRequestView req;
        RadixRouter::MatchResult routeMatch;
        MsgBuffer outBuf;
    };

    void onConnection(const TcpConnectionPtr &conn);
    void onMessage(const TcpConnectionPtr &conn, MsgBuffer *buf);

    TcpServer tcpServer_;
    HttpHandler handler_;
    RadixRouter router_;
    HttpParserLimits limits_;
    bool includeDate_{false};
};

}
}
