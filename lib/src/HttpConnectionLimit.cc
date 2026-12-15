#include "HttpConnectionLimit.h"
#include <ultrantor/utils/Logger.h>

using namespace drogon;

void HttpConnectionLimit::setMaxConnectionNum(size_t num)
{
    maxConnectionNum_ = num;
}

void HttpConnectionLimit::setMaxConnectionNumPerIP(size_t num)
{
    maxConnectionNumPerIP_ = num;
}
bool HttpConnectionLimit::incrementCountersLocked(const std::string &peerIp)
{
    const size_t oldCount =
        connectionNum_.fetch_add(1, std::memory_order_relaxed);
    if (oldCount >= maxConnectionNum_)
    {
        connectionNum_.fetch_sub(1, std::memory_order_relaxed);
        return false;
    }
    if (maxConnectionNumPerIP_ > 0)
    {
        if (++ipConnectionsMap_[peerIp] > maxConnectionNumPerIP_)
        {
            auto iter = ipConnectionsMap_.find(peerIp);
            if (iter != ipConnectionsMap_.end() && --iter->second == 0)
            {
                ipConnectionsMap_.erase(iter);
            }
            connectionNum_.fetch_sub(1, std::memory_order_relaxed);
            return false;
        }
    }
    return true;
}

void HttpConnectionLimit::decrementCountersLocked(const std::string &peerIp)
{
    connectionNum_.fetch_sub(1, std::memory_order_relaxed);
    if (!peerIp.empty())
    {
        auto iter = ipConnectionsMap_.find(peerIp);
        if (iter != ipConnectionsMap_.end() && --iter->second == 0)
        {
            ipConnectionsMap_.erase(iter);
        }
    }
}

bool HttpConnectionLimit::tryAddAcceptedConnection(const std::string &peerIp)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!incrementCountersLocked(peerIp))
        return false;
    ++acceptedPending_[peerIp];
    return true;
}

void HttpConnectionLimit::releaseAcceptedConnection(const std::string &peerIp)
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto iter = acceptedPending_.find(peerIp);
    if (iter == acceptedPending_.end() || iter->second == 0)
        return;
    if (--iter->second == 0)
        acceptedPending_.erase(iter);
    decrementCountersLocked(peerIp);
}

bool HttpConnectionLimit::tryAddConnection(
    const ultrantor::TcpConnectionPtr &conn, bool *transferredFromAccept)
{
    assert(conn->connected());
    if (transferredFromAccept)
        *transferredFromAccept = false;
    const std::string peerIp = conn->peerAddr().toIp();
    std::lock_guard<std::mutex> lock(mutex_);
    {
        auto iter = acceptedPending_.find(peerIp);
        if (iter != acceptedPending_.end() && iter->second > 0)
        {
            if (--iter->second == 0)
                acceptedPending_.erase(iter);
            admittedConnections_[conn] =
                maxConnectionNumPerIP_ > 0 ? peerIp : std::string{};
            if (transferredFromAccept)
                *transferredFromAccept = true;
            return true;
        }
    }
    if (!incrementCountersLocked(peerIp))
        return false;
    admittedConnections_[conn] =
        maxConnectionNumPerIP_ > 0 ? peerIp : std::string{};
    return true;
}

void HttpConnectionLimit::releaseConnection(
    const ultrantor::TcpConnectionPtr &conn)
{
    assert(!conn->connected());
    std::lock_guard<std::mutex> lock(mutex_);
    auto admitted = admittedConnections_.find(conn);
    if (admitted == admittedConnections_.end())
    {
        return;
    }
    std::string ip = std::move(admitted->second);
    admittedConnections_.erase(admitted);
    decrementCountersLocked(ip);
}
