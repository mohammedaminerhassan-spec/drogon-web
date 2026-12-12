#include "HttpConnectionLimit.h"
#include <trantor/utils/Logger.h>

using namespace drogon;

void HttpConnectionLimit::setMaxConnectionNum(size_t num)
{
    maxConnectionNum_ = num;
}

void HttpConnectionLimit::setMaxConnectionNumPerIP(size_t num)
{
    maxConnectionNumPerIP_ = num;
}

bool HttpConnectionLimit::tryAddConnection(
    const trantor::TcpConnectionPtr &conn)
{
    assert(conn->connected());
    const size_t oldCount =
        connectionNum_.fetch_add(1, std::memory_order_relaxed);
    if (oldCount >= maxConnectionNum_)
    {
        connectionNum_.fetch_sub(1, std::memory_order_relaxed);
        return false;
    }
    std::string ip;
    if (maxConnectionNumPerIP_ > 0)
    {
        ip = conn->peerAddr().toIp();
        std::lock_guard<std::mutex> lock(mutex_);
        if (++ipConnectionsMap_[ip] > maxConnectionNumPerIP_)
        {
            auto iter = ipConnectionsMap_.find(ip);
            if (iter != ipConnectionsMap_.end() &&
                --iter->second == 0)
            {
                ipConnectionsMap_.erase(iter);
            }
            connectionNum_.fetch_sub(1, std::memory_order_relaxed);
            return false;
        }
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        admittedConnections_[conn] = ip;
    }
    return true;
}

void HttpConnectionLimit::releaseConnection(
    const trantor::TcpConnectionPtr &conn)
{
    assert(!conn->connected());
    std::string ip;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto admitted = admittedConnections_.find(conn);
        if (admitted == admittedConnections_.end())
        {
            return;
        }
        ip = std::move(admitted->second);
        admittedConnections_.erase(admitted);
    }
    connectionNum_.fetch_sub(1, std::memory_order_relaxed);
    if (!ip.empty())
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto iter = ipConnectionsMap_.find(ip);
        if (iter != ipConnectionsMap_.end() && --iter->second == 0)
        {
            ipConnectionsMap_.erase(iter);
        }
    }
}
