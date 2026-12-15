#pragma once

#include <drogon/Session.h>
#include <drogon/drogon_callbacks.h>
#include <drogon/CacheMap.h>
#include <ultrantor/utils/NonCopyable.h>
#include <ultrantor/net/EventLoop.h>
#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <mutex>
#include <vector>

namespace drogon
{
class SessionManager : public ultrantor::NonCopyable
{
  public:
    using IdGeneratorCallback = std::function<std::string()>;

    SessionManager(
        ultrantor::EventLoop *loop,
        size_t timeout,
        const std::vector<AdviceStartSessionCallback> &startAdvices,
        const std::vector<AdviceDestroySessionCallback> &destroyAdvices,
        IdGeneratorCallback idGeneratorCallback);

    ~SessionManager()
    {
        sessionMapPtr_.reset();
    }
    SessionPtr getSession(const std::string &sessionID, bool needToSet);
    void changeSessionId(const SessionPtr &sessionPtr);

  private:
    static constexpr size_t kMaxSessions = 100000;

    std::string generateSessionId(const std::string &excludeId);

    std::unique_ptr<CacheMap<std::string, SessionPtr>> sessionMapPtr_;
    ultrantor::EventLoop *loop_;
    size_t timeout_;
    const std::vector<AdviceStartSessionCallback> &sessionStartAdvices_;
    const std::vector<AdviceDestroySessionCallback> &sessionDestroyAdvices_;
    IdGeneratorCallback idGeneratorCallback_;
    std::atomic<size_t> rejectedSessionCount_{0};
    mutable std::recursive_mutex rotationMutex_;
};
}
