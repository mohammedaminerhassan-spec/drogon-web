#pragma once
#ifdef USE_HTTP3

#include "../impl_forwards.h"
#include <ultrantor/net/EventLoop.h>
#include <ultrantor/net/TLSPolicy.h>
#include <ultrantor/utils/NonCopyable.h>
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
class Http3Client : public ultrantor::NonCopyable
{
  public:
    struct Impl;

    explicit Http3Client(ultrantor::EventLoop *loop);
    ~Http3Client();

    utils::Task<HttpResponsePtr> sendRequest(const HttpRequestPtr &req,
                                             std::string host,
                                             uint16_t port,
                                             double timeoutSec);

    void setTlsPolicy(const ultrantor::TLSPolicyPtr &policy);
    void setMaxResponseBodySize(std::size_t maxSize);

  private:
    std::shared_ptr<Impl> impl_;
};

std::shared_ptr<Http3Client> makeHttp3Client(ultrantor::EventLoop *loop);

}
}

#endif
