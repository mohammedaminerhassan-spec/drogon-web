#pragma once

#include <drogon/orm/DbListener.h>
#include <ultrantor/net/EventLoopThread.h>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
#include "./PgConnection.h"

namespace drogon
{
namespace orm
{
class PgListener : public DbListener,
                   public std::enable_shared_from_this<PgListener>
{
  public:
    PgListener(std::string connInfo, ultrantor::EventLoop *loop);
    ~PgListener() override;
    void init() noexcept;

    ultrantor::EventLoop *loop() const
    {
        return loop_;
    }

    void listen(const std::string &channel,
                MessageCallback messageCallback) noexcept override;
    void unlisten(const std::string &channel) noexcept override;
    void onMessage(const std::string &channel,
                   const std::string &message) const noexcept;
    void listenAll() noexcept;
    void listenNext() noexcept;

  private:
    static std::string escapeIdentifier(const PgConnectionPtr &conn,
                                        const char *str,
                                        size_t length);

    void listenInLoop(const std::string &channel,
                      bool listen,
                      std::shared_ptr<unsigned int> = nullptr);

    PgConnectionPtr newConnection(std::shared_ptr<unsigned int> = nullptr);

    std::string connectionInfo_;
    std::unique_ptr<ultrantor::EventLoopThread> threadPtr_;
    ultrantor::EventLoop *loop_;
    DbConnectionPtr connHolder_;
    DbConnectionPtr conn_;
    std::deque<std::pair<bool, std::string>> listenTasks_;
    std::unordered_map<std::string, std::vector<MessageCallback>>
        listenChannels_;
};

}
}
