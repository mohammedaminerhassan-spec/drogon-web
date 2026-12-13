#pragma once
#ifdef USE_HTTP3

#include "../impl_forwards.h"
#include <trantor/net/EventLoop.h>
#include <trantor/net/TLSPolicy.h>
#include <trantor/utils/NonCopyable.h>
#include <drogon/utils/coroutine.h>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace drogon
{
namespace utils
{
template <typename T>
using Task = ::drogon::Task<T>;
}
}

namespace drogon
{
namespace http3
{
class Http3Client : public trantor::NonCopyable
{
  public:
    struct Impl;

    explicit Http3Client(trantor::EventLoop *loop);
    ~Http3Client();

    utils::Task<HttpResponsePtr> sendRequest(const HttpRequestPtr &req,
                                             std::string host,
                                             uint16_t port,
                                             double timeoutSec);

    void setTlsPolicy(const trantor::TLSPolicyPtr &policy);
    void setMaxResponseBodySize(std::size_t maxSize);

  private:
    std::shared_ptr<Impl> impl_;
};

std::shared_ptr<Http3Client> makeHttp3Client(trantor::EventLoop *loop);

}
}

#endif
