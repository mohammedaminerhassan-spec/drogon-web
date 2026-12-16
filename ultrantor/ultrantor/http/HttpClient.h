#pragma once

#include <ultrantor/exports.h>
#include <ultrantor/http/HttpParser.h>
#include <ultrantor/net/EventLoop.h>
#include <ultrantor/net/InetAddress.h>
#include <ultrantor/net/TcpClient.h>
#include <ultrantor/utils/MsgBuffer.h>
#include <ultrantor/utils/NonCopyable.h>
#include <cstddef>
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

/**
 * @brief Ultra-fast, EventLoop-affine non-blocking HTTP/1.1 Client with
 *        keep-alive connection reuse and zero-copy response parsing.
 */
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
    void setMaxPendingRequests(std::size_t maxPending) noexcept
    {
        maxPending_ = maxPending;
    }
    void setParserLimits(HttpParserLimits limits) noexcept
    {
        limits_ = limits;
    }

    EventLoop *getLoop() const noexcept
    {
        return loop_;
    }

  private:
    struct PendingRequest
    {
        HttpClientRequest req;
        HttpClientCallback cb;
        TimerId timerId{InvalidTimerId};
        bool headMethod{false};
        bool completed{false};
    };

    void sendRequestInLoop(HttpClientRequest req, HttpClientCallback cb);
    void connectInLoop();
    void dispatchNextInLoop();
    void onConnection(const TcpConnectionPtr &conn);
    void onMessage(const TcpConnectionPtr &conn, MsgBuffer *buf);
    void failAllPending(ClientError err);
    void serializeRequest(const HttpClientRequest &req, MsgBuffer &out) const;

    EventLoop *loop_;
    InetAddress serverAddr_;
    bool useSSL_{false};
    TLSPolicyPtr tlsPolicy_;
    std::shared_ptr<TcpClient> tcpClient_;
    TcpConnectionPtr conn_;
    bool connecting_{false};
    std::deque<std::shared_ptr<PendingRequest>> pending_;
    std::size_t maxPending_{4096};
    HttpParserLimits limits_;
    HttpResponseParser parser_;
    MsgBuffer sendBuf_{4096};
    std::string defaultHost_;
};

}  // namespace http
}  // namespace ultrantor
