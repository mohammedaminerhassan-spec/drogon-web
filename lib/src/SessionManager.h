#pragma once

#include <drogon/Session.h>
#include <drogon/drogon_callbacks.h>
#include <drogon/CacheMap.h>
#include <trantor/utils/NonCopyable.h>
#include <trantor/net/EventLoop.h>
#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <mutex>
#include <vector>

namespace drogon
{
class SessionManager : public trantor::NonCopyable
{
  public:
    using IdGeneratorCallback = std::function<std::string()>;

    SessionManager(
        trantor::EventLoop *loop,
        size_t timeout,
        const std::vector<AdviceStartSessionCallback> &startAdvices,
        const std::vector<AdviceDestroySessionCallback> &destroyAdvices,
        IdGeneratorCallback idGeneratorCallback);

    ~SessionManager()
    {
        sessionMapPtr_.reset();
    }
    /**
     * Return the session for @p sessionID, creating one if needed. The
     * result is never null: at the session cap a non-persisted ephemeral
     * session is returned instead (see getSession in the .cc), so callers
     * may always dereference it.
     */
    SessionPtr getSession(const std::string &sessionID, bool needToSet);
    void changeSessionId(const SessionPtr &sessionPtr);

  private:
    // Hard bound on live sessions, applied regardless of timeout_
    // (including timeout_ == 0). Enforced against CacheMap::size() at
    // creation time, so the count can never drift from the map contents
    // the way callback-based counting does (CacheMap fires insert/erase
    // callbacks even for no-op operations). Rejection rather than
    // eviction: evicting a live session to admit a flood would let an
    // attacker log out existing users.
    static constexpr size_t kMaxSessions = 100000;

    std::string generateSessionId(const std::string &excludeId);

    std::unique_ptr<CacheMap<std::string, SessionPtr>> sessionMapPtr_;
    trantor::EventLoop *loop_;
    size_t timeout_;
    const std::vector<AdviceStartSessionCallback> &sessionStartAdvices_;
    const std::vector<AdviceDestroySessionCallback> &sessionDestroyAdvices_;
    IdGeneratorCallback idGeneratorCallback_;
    std::atomic<size_t> rejectedSessionCount_{0};
};
}
