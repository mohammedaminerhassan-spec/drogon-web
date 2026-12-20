#pragma once

#include <string>
#include <unordered_map>
#include <atomic>
#include <cstddef>
#include <mutex>
#include <ultrantor/net/TcpConnection.h>

namespace drogon
{
class HttpConnectionLimit
{
  public:
    static HttpConnectionLimit &instance()
    {
        static HttpConnectionLimit inst;
        return inst;
    }

    size_t getConnectionNum() const
    {
        return connectionNum_.load(std::memory_order_relaxed);
    }
    void setMaxConnectionNum(size_t num);
    void setMaxConnectionNumPerIP(size_t num);

    bool tryAddConnection(const ultrantor::TcpConnectionPtr &conn,
                          bool *transferredFromAccept = nullptr);
    void releaseConnection(const ultrantor::TcpConnectionPtr &conn);
    bool tryAddAcceptedConnection(const std::string &peerIp);
    void releaseAcceptedConnection(const std::string &peerIp);
    // Shutdown escalation: force-close every admitted connection so an
    // in-flight request that never responds cannot block the drain deadline.
    // Counters are deliberately left as-is (the process is shutting down).
    void forceCloseAllConnections();

  private:
    bool incrementCountersLocked(const std::string &peerIp);
    void decrementCountersLocked(const std::string &peerIp);

    std::mutex mutex_;

    size_t maxConnectionNum_{100000};
    std::atomic<size_t> connectionNum_{0};

    size_t maxConnectionNumPerIP_{0};
    std::unordered_map<std::string, size_t> ipConnectionsMap_;
    std::unordered_map<ultrantor::TcpConnectionPtr, std::string>
        admittedConnections_;
    std::unordered_map<std::string, size_t> acceptedPending_;
};
}
