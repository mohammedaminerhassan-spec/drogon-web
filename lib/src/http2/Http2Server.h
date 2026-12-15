#pragma once

#include <ultrantor/net/TcpConnection.h>
#include <ultrantor/utils/MsgBuffer.h>
#include <cstddef>
#include <memory>

namespace drogon
{
class Http2Session : public std::enable_shared_from_this<Http2Session>
{
  public:
    static std::shared_ptr<Http2Session> create(
        const ultrantor::TcpConnectionPtr &conn);

    ~Http2Session();
    void onMessage(ultrantor::MsgBuffer *buf);
    void onDisconnect();
    struct Impl;
    Http2Session() = default;

  private:
    std::shared_ptr<Impl> impl_;
};
enum class Http2ProbeResult
{
    kNotHttp2,
    kHttp2,
    kNeedMoreData
};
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

}
