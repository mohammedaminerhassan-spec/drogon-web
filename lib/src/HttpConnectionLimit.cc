#include "HttpConnectionLimit.h"
#include <ultrantor/utils/Logger.h>
#include <vector>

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

// Reserves a connection slot at accept() time, keyed by peer IP (a count, not
// a per-fd token). The reservation is later consumed by tryAddConnection()
// (any connection from that IP may take it) or released by
// releaseAcceptedConnection() on disconnect-without-context.
//
// KNOWN LIMITATION (audit AG3-08, hypothesis): because reservations are keyed
// by IP rather than by fd, (a) a connection whose own accept-time reservation
// failed can consume a different connection's reservation from the same IP
// (counts still balance), and (b) IF the underlying network library ever
// dropped an accepted fd without ever firing the connect/disconnect connection
// callbacks, the reserved slot would leak permanently and eventually saturate
// maxConnectionNum. A time-based sweep would require per-reservation
// timestamps and careful counter reconciliation in this lock-guarded path; it
// is intentionally NOT added here until the library's callback guarantee is
// confirmed, to avoid regressing the (correct) common path. See also
// HttpConnectionContext::acceptedAt, which timestamps established connections.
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

void HttpConnectionLimit::forceCloseAllConnections()
{
    // Snapshot and detach the admitted set under the lock, then force-close
    // outside it: forceClose() may synchronously drive disconnect callbacks
    // that call back into releaseConnection(), which re-acquires mutex_.
    // Because the map was cleared, those callbacks find nothing and the
    // connection counters are intentionally left untouched (shutdown path).
    std::vector<ultrantor::TcpConnectionPtr> conns;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        conns.reserve(admittedConnections_.size());
        for (const auto &entry : admittedConnections_)
        {
            conns.push_back(entry.first);
        }
        admittedConnections_.clear();
    }
    for (auto &conn : conns)
    {
        // forceClose() marshals onto the connection's own loop and is a
        // no-op unless it is still Connected/Disconnecting, so calling it
        // unconditionally avoids reading another loop's connection state
        // from this thread.
        if (conn)
        {
            conn->forceClose();
        }
    }
}
