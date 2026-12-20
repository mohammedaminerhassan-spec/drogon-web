#include "SessionManager.h"
#include <drogon/utils/Utilities.h>
#include <string_view>

using namespace drogon;

namespace
{
bool hasValidSessionIdChars(std::string_view id)
{
    if (id.empty())
        return false;
    for (const unsigned char c : id)
    {
        const bool octet = c == 0x21 || (c >= 0x23 && c <= 0x2B) ||
                           (c >= 0x2D && c <= 0x3A) ||
                           (c >= 0x3C && c <= 0x5B) || (c >= 0x5D && c <= 0x7E);
        if (!octet)
            return false;
    }
    return true;
}
}

SessionManager::SessionManager(
    ultrantor::EventLoop *loop,
    size_t timeout,
    const std::vector<AdviceStartSessionCallback> &startAdvices,
    const std::vector<AdviceDestroySessionCallback> &destroyAdvices,
    IdGeneratorCallback idGeneratorCallback)
    : loop_(loop),
      timeout_(timeout),
      sessionStartAdvices_(startAdvices),
      sessionDestroyAdvices_(destroyAdvices),
      idGeneratorCallback_(idGeneratorCallback)
{
    if (timeout_ > 0)
    {
        size_t wheelNum = 1;
        size_t bucketNum = 0;
        if (timeout_ < 500)
        {
            bucketNum = timeout_ + 1;
        }
        else
        {
            auto tmpTimeout = timeout_;
            bucketNum = 100;
            while (tmpTimeout > 100)
            {
                ++wheelNum;
                tmpTimeout = tmpTimeout / 100;
            }
        }

        sessionMapPtr_ = std::unique_ptr<CacheMap<std::string, SessionPtr>>(
            new CacheMap<std::string, SessionPtr>(
                loop_,
                1.0,
                wheelNum,
                bucketNum,
                [this](const std::string &key) {
                    for (auto &advice : sessionStartAdvices_)
                    {
                        advice(key);
                    }
                },
                [this](const std::string &key) {
                    for (auto &advice : sessionDestroyAdvices_)
                    {
                        advice(key);
                    }
                }));
    }
    else if (timeout_ == 0)
    {
        sessionMapPtr_ = std::unique_ptr<CacheMap<std::string, SessionPtr>>(
            new CacheMap<std::string, SessionPtr>(
                loop_,
                0,
                0,
                0,
                [this](const std::string &key) {
                    for (auto &advice : sessionStartAdvices_)
                    {
                        advice(key);
                    }
                },
                [this](const std::string &key) {
                    for (auto &advice : sessionDestroyAdvices_)
                    {
                        advice(key);
                    }
                }));
    }
}

std::string SessionManager::generateSessionId(const std::string &excludeId)
{
    std::string candidate;
    for (int attempt = 0; attempt < 16; ++attempt)
    {
        candidate = idGeneratorCallback_ ? idGeneratorCallback_()
                                         : std::string{};
        if (!hasValidSessionIdChars(candidate) || candidate == excludeId)
            continue;
        if (sessionMapPtr_->find(candidate))
            continue;
        return candidate;
    }
    LOG_ERROR << "Session ID generator did not produce a usable unique ID; "
                 "falling back to a generated secure token";
    for (int attempt = 0; attempt < 16; ++attempt)
    {
        candidate = utils::getSecureTokenHex(16);
        if (candidate == excludeId)
            continue;
        if (!sessionMapPtr_->find(candidate))
            return candidate;
    }
    LOG_ERROR << "Secure token fallback also failed to produce a "
                 "usable unique session ID";
    return std::string{};
}

SessionPtr SessionManager::getSession(const std::string &sessionID,
                                      bool needToSet)
{
    std::string effectiveId = sessionID;
    bool effectiveNeedToSet = needToSet;
    bool create = false;
    if (sessionID.empty())
    {
        effectiveId = generateSessionId({});
        effectiveNeedToSet = true;
        create = true;
    }
    else if (sessionMapPtr_->find(sessionID))
    {
        if (needToSet)
        {
            effectiveId = generateSessionId(sessionID);
            effectiveNeedToSet = true;
            create = true;
        }
    }
    else
    {
        if (!needToSet || !hasValidSessionIdChars(sessionID))
            effectiveId = generateSessionId(sessionID);
        effectiveNeedToSet = true;
        create = true;
    }

    if (effectiveId.empty())
    {
        LOG_ERROR << "No usable session ID available; returning a "
                     "non-persisted session";
        return std::shared_ptr<Session>(new Session(effectiveId, false));
    }

    if (create && sessionMapPtr_->size() >= kMaxSessions)
    {
        const size_t rejected = rejectedSessionCount_.fetch_add(1) + 1;
        if (rejected == 1 || rejected % 1000 == 0)
        {
            LOG_WARN << "Session limit (" << kMaxSessions
                     << ") reached, returning a non-persisted session";
        }
        return std::shared_ptr<Session>(new Session(effectiveId, false));
    }

    SessionPtr sessionPtr;
    sessionMapPtr_->modify(
        effectiveId,
        [&sessionPtr, &effectiveId, effectiveNeedToSet](
            SessionPtr &sessionInCache) {
            if (sessionInCache)
            {
                sessionPtr = sessionInCache;
            }
            else
            {
                sessionPtr = std::shared_ptr<Session>(
                    new Session(effectiveId, effectiveNeedToSet));
                sessionInCache = sessionPtr;
            }
        },
        timeout_);

    return sessionPtr;
}

void SessionManager::changeSessionId(const SessionPtr &sessionPtr)
{
    std::lock_guard<std::recursive_mutex> rotationLock(rotationMutex_);
    if (!sessionPtr)
    {
        LOG_ERROR << "changeSessionId called with a null session";
        return;
    }
    auto oldId = sessionPtr->sessionId();
    auto newId = generateSessionId(oldId);
    if (newId.empty() || newId == oldId)
    {
        LOG_ERROR << "Failed to rotate session ID, keeping the current one";
        return;
    }
    SessionPtr existing;
    const bool persisted =
        sessionMapPtr_->findAndFetch(oldId, existing) &&
        existing == sessionPtr;
    sessionPtr->setSessionId(newId);
    if (!persisted)
    {
        sessionPtr->markSet();
        LOG_WARN << "Session ID rotation requested on a non-persisted "
                    "session; rotation ignored";
        return;
    }
    sessionMapPtr_->insert(newId, sessionPtr, timeout_);
    // Rotation re-keys the live Session: start advice fires for newId and
    // destroy advice for oldId, symmetrically. (Audit AG3-17 considered
    // suppressing the destroy advice, but doing so while start(newId) still
    // fires would leak refcount/state in apps that track sessions via these
    // callbacks; the symmetric behavior matches upstream drogon. The old id
    // mapping genuinely goes away, so destroy(oldId) is meaningful.)
    sessionMapPtr_->erase(oldId);
}
