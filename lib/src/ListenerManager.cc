#include "ListenerManager.h"
#include <drogon/config.h>
#include <fcntl.h>
#include <ultrantor/utils/Logger.h>
#include <algorithm>
#include <future>
#include <stdexcept>
#include "HttpAppFrameworkImpl.h"
#include "HttpServer.h"
#ifndef _WIN32
#include <sys/file.h>
#include <unistd.h>
#endif

namespace drogon
{
#ifndef _WIN32
class DrogonFileLocker : public ultrantor::NonCopyable
{
  public:
    DrogonFileLocker()
    {
        fd_ = open("/tmp/drogon.lock", O_TRUNC | O_CREAT, 0666);
        if (fd_ < 0)
        {
            // Best-effort cross-process lock. If it cannot be opened, the
            // port probe below may race another instance, but we must not
            // call flock(-1)/close(-1).
            LOG_WARN << "DrogonFileLocker: could not open /tmp/drogon.lock; "
                        "instance port lock not held";
            return;
        }
        flock(fd_, LOCK_EX);
    }

    ~DrogonFileLocker()
    {
        if (fd_ >= 0)
        {
            close(fd_);
            fd_ = -1;
        }
    }

  private:
    int fd_{-1};
};

#endif
}

using namespace ultrantor;
using namespace drogon;

void ListenerManager::addListener(
    const std::string &ip,
    uint16_t port,
    bool useSSL,
    const std::string &certFile,
    const std::string &keyFile,
    const std::vector<std::pair<std::string, std::string>> &sslConfCmds)
{
    if (useSSL && !utils::supportsTls())
    {
        // Fail loudly at configuration time: silently downgrading to a
        // plaintext listener on an intended HTTPS port is a security hazard.
        LOG_ERROR << "Can't use SSL without OpenSSL found in your system";
        throw std::runtime_error(
            "addListener(): SSL requested but TLS support is unavailable");
    }
    listeners_.emplace_back(
        ip, port, useSSL, certFile, keyFile, sslConfCmds);
}

std::vector<ultrantor::InetAddress> ListenerManager::getListeners() const
{
    return addresses_;
}

void ListenerManager::createListeners(
    const std::string &globalCertFile,
    const std::string &globalKeyFile,
    const std::vector<std::pair<std::string, std::string>> &sslConfCmds,
    const std::vector<ultrantor::EventLoop *> &ioLoops)
{
    LOG_TRACE << "thread num=" << ioLoops.size();
#ifdef __linux__
    for (size_t i = 0; i < ioLoops.size(); ++i)
    {
        for (auto const &listener : listeners_)
        {
            auto const &ip = listener.ip_;
            bool isIpv6 = (ip.find(':') != std::string::npos);
            InetAddress listenAddress(ip, listener.port_, isIpv6);
            if (listenAddress.isUnspecified())
            {
                LOG_FATAL << "Failed to parse IP address '" << ip
                          << "'. (Note: FQDN/domain names/hostnames are not "
                             "supported. Including 'localhost')";
                abort();
            }
            if (i == 0 && !app().reusePort())
            {
                DrogonFileLocker lock;
                TcpServer server(HttpAppFrameworkImpl::instance().getLoop(),
                                 listenAddress,
                                 "drogonPortTest",
                                 true,
                                 false);
            }
            std::shared_ptr<HttpServer> serverPtr =
                std::make_shared<HttpServer>(ioLoops[i],
                                             listenAddress,
                                             "drogon");
            if (beforeListenSetSockOptCallback_)
            {
                serverPtr->setBeforeListenSockOptCallback(
                    beforeListenSetSockOptCallback_);
            }
            if (afterAcceptSetSockOptCallback_)
            {
                serverPtr->setAfterAcceptSockOptCallback(
                    afterAcceptSetSockOptCallback_);
            }
            if (connectionCallback_)
            {
                serverPtr->setConnectionCallback(connectionCallback_);
            }

            if (listener.useSSL_ && utils::supportsTls())
            {
                auto cert = listener.certFile_;
                auto key = listener.keyFile_;
                if (cert.empty())
                    cert = globalCertFile;
                if (key.empty())
                    key = globalKeyFile;
                if (cert.empty() || key.empty())
                {
                    std::cerr
                        << "You can't use https without cert file or key file"
                        << std::endl;
                    exit(1);
                }
                auto cmds = sslConfCmds;
                std::copy(listener.sslConfCmds_.begin(),
                          listener.sslConfCmds_.end(),
                          std::back_inserter(cmds));
                auto policy =
                    ultrantor::TLSPolicy::defaultServerPolicy(cert, key);
                policy->setConfCmds(cmds);
                serverPtr->enableSSL(std::move(policy));
            }
            servers_.push_back(serverPtr);
        }
    }
#else

    if (!listeners_.empty())
    {
        listeningThread_ =
            std::make_unique<EventLoopThread>("DrogonListeningLoop");
        listeningThread_->run();
        for (auto const &listener : listeners_)
        {
            auto ip = listener.ip_;
            bool isIpv6 = (ip.find(':') != std::string::npos);
            auto serverPtr = std::make_shared<HttpServer>(
                listeningThread_->getLoop(),
                InetAddress(ip, listener.port_, isIpv6),
                "drogon");
            if (listener.useSSL_ && utils::supportsTls())
            {
                auto cert = listener.certFile_;
                auto key = listener.keyFile_;
                if (cert.empty())
                    cert = globalCertFile;
                if (key.empty())
                    key = globalKeyFile;
                if (cert.empty() || key.empty())
                {
                    std::cerr
                        << "You can't use https without cert file or key file"
                        << std::endl;
                    exit(1);
                }
                auto cmds = sslConfCmds;
                std::copy(listener.sslConfCmds_.begin(),
                          listener.sslConfCmds_.end(),
                          std::back_inserter(cmds));
                auto policy =
                    ultrantor::TLSPolicy::defaultServerPolicy(cert, key);
                policy->setConfCmds(cmds);
                serverPtr->enableSSL(std::move(policy));
            }
            if (beforeListenSetSockOptCallback_)
            {
                serverPtr->setBeforeListenSockOptCallback(
                    beforeListenSetSockOptCallback_);
            }
            if (afterAcceptSetSockOptCallback_)
            {
                serverPtr->setAfterAcceptSockOptCallback(
                    afterAcceptSetSockOptCallback_);
            }
            serverPtr->setIoLoops(ioLoops);
            if (connectionCallback_)
            {
                serverPtr->setConnectionCallback(connectionCallback_);
            }
            servers_.push_back(serverPtr);
        }
    }
#endif
    for (auto &server : servers_)
    {
        addresses_.emplace_back(server->address());
    }
}

void ListenerManager::startListening()
{
    for (auto &server : servers_)
    {
        server->start();
    }
}

void ListenerManager::stopListening(const std::vector<EventLoop *> &ioLoops)
{
    for (auto &serverPtr : servers_)
    {
        serverPtr->stop();
    }
    for (auto *loop : ioLoops)
    {
        std::promise<void> closed;
        loop->queueInLoop([&closed]() { closed.set_value(); });
        closed.get_future().wait();
    }
    if (listeningThread_)
    {
        auto loop = listeningThread_->getLoop();
        assert(!loop->isInLoopThread());
        loop->queueInLoop([loop]() { loop->quit(); });
        listeningThread_->wait();
    }
}

void ListenerManager::reloadSSLFiles()
{
    for (auto &server : servers_)
    {
        server->reloadSSL();
    }
}
