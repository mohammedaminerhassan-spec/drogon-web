#pragma once
#include <ultrantor/exports.h>
#include <memory>
#include <ultrantor/net/EventLoop.h>
#include <ultrantor/net/InetAddress.h>

namespace ultrantor
{
class ULTRANTOR_EXPORT Resolver
{
  public:
    using Callback = std::function<void(const ultrantor::InetAddress&)>;
    using ResolverResultsCallback =
        std::function<void(const std::vector<ultrantor::InetAddress>&)>;
    static std::shared_ptr<Resolver> newResolver(EventLoop* loop = nullptr,
                                                 size_t timeout = 60);
    virtual void resolve(const std::string& hostname,
                         const Callback& callback) = 0;
    virtual void resolve(const std::string& hostname,
                         const ResolverResultsCallback& callback) = 0;

    virtual ~Resolver()
    {
    }
    static bool isCAresUsed();
};
}