#pragma once

#include <ultrantor/exports.h>
#include <ultrantor/http/HttpParser.h>
#include <ultrantor/net/EventLoop.h>
#include <ultrantor/net/InetAddress.h>
#include <ultrantor/net/TcpClient.h>
#include <ultrantor/utils/MsgBuffer.h>
#include <ultrantor/utils/NonCopyable.h>
#include <chrono>
#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ultrantor
{
namespace http
{

enum class ClientError : std::uint8_t
{
    kOk = 0,
    kConnectionFailed,
    kDisconnected,
    kTimeout,
    kParseError
};

struct HttpClientRequest
{
    std::string method{"GET"};
    std::string path{"/"};
    std::string host;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    bool keepAlive{true};
    double timeoutSeconds{30.0};
};

using HttpClientCallback =
    std::function<void(ClientError, const HttpResponseView *)>;

class ULTRANTOR_EXPORT HttpClient
    : public NonCopyable,
      public std::enable_shared_from_this<HttpClient>
{
  public:
    static std::shared_ptr<HttpClient> newHttpClient(
        EventLoop *loop,
        const InetAddress &serverAddr,
        bool useSSL = false,
        TLSPolicyPtr tlsPolicy = nullptr);

    HttpClient(EventLoop *loop,
               const InetAddress &serverAddr,
               bool useSSL = false,
               TLSPolicyPtr tlsPolicy = nullptr);
    ~HttpClient();

    void sendRequest(HttpClientRequest req, HttpClientCallback cb);
    void sendRequestView(std::string_view method,
                         std::string_view path,
                         std::string_view host,
                         const HttpHeaderView *headers,
                         std::size_t headerCount,
                         std::string_view body,
                         bool keepAlive,
                         double timeoutSeconds,
                         HttpClientCallback cb);
    void setMaxPendingRequests(std::size_t maxPending) noexcept
    {
        maxPending_ = maxPending;
    }
    void setPipeliningEnabled(bool enable) noexcept
    {
        pipeliningEnabled_ = enable;
    }
    void setParserLimits(HttpParserLimits limits) noexcept
    {
        limits_ = limits;
        // The parser was constructed from the initial limits; rebuild it
        // so the new limits actually take effect (drive-by fix: this
        // previously only updated the stored copy). Note this drops any
        // in-flight chunked-decode state - call before sending requests.
        parser_ = HttpResponseParser(limits_);
    }

    const HttpParserLimits &parserLimits() const noexcept
    {
        return limits_;
    }

    EventLoop *getLoop() const noexcept
    {
        return loop_;
    }

  private:
    struct PendingRequest
    {
        std::optional<HttpClientRequest> deferredReq;
        HttpClientCallback cb;
        std::chrono::steady_clock::time_point deadline{};
        bool hasDeadline{false};
        bool headMethod{false};
        bool sent{false};
    };

    void sendRequestInLoop(HttpClientRequest req, HttpClientCallback cb);
    void sendRequestViewInLoop(std::string_view method,
                               std::string_view path,
                               std::string_view host,
                               const HttpHeaderView *headers,
                               std::size_t headerCount,
                               std::string_view body,
                               bool keepAlive,
                               double timeoutSeconds,
                               HttpClientCallback cb);
    void connectInLoop();
    void dispatchNextInLoop();
    void onConnection(const TcpConnectionPtr &conn);
    void onMessage(const TcpConnectionPtr &conn, MsgBuffer *buf);
    void onDeadlineTimer();
    void scheduleDeadlineTimer();
    void failAllPending(ClientError err);
    void serializeRequest(const HttpClientRequest &req, MsgBuffer &out) const;
    void serializeRequestView(std::string_view method,
                              std::string_view path,
                              std::string_view host,
                              const HttpHeaderView *headers,
                              std::size_t headerCount,
                              std::string_view body,
                              bool keepAlive,
                              MsgBuffer &out) const;

    EventLoop *loop_;
    InetAddress serverAddr_;
    bool useSSL_{false};
    TLSPolicyPtr tlsPolicy_;
    std::shared_ptr<TcpClient> tcpClient_;
    TcpConnectionPtr conn_;
    bool connecting_{false};
    bool pipeliningEnabled_{false};
    std::deque<PendingRequest> pending_;
    std::size_t maxPending_{4096};
    TimerId deadlineTimerId_{InvalidTimerId};
    HttpParserLimits limits_;
    HttpResponseParser parser_;
    HttpResponseView resp_;
    MsgBuffer sendBuf_{4096};
    std::string defaultHost_;
};

}
}
