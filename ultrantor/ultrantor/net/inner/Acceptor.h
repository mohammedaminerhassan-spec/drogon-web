#pragma once

#include <ultrantor/net/EventLoop.h>
#include <ultrantor/utils/NonCopyable.h>
#include "Socket.h"
#include <ultrantor/net/InetAddress.h>
// Public path form: Channel.h lives in net/ (not net/inner/), and this
// header is included by out-of-tree consumers (e.g. phase_ub10 test)
// that only see the public include root.
#include <ultrantor/net/Channel.h>
#include <functional>

namespace ultrantor
{
using NewConnectionCallback = std::function<void(int fd, const InetAddress &)>;
using AcceptorSockOptCallback = std::function<void(int)>;
class Acceptor : NonCopyable
{
  public:
    Acceptor(EventLoop *loop,
             const InetAddress &addr,
             bool reUseAddr = true,
             bool reUsePort = true);
    ~Acceptor();
    const InetAddress &addr() const
    {
        return addr_;
    }
    void setNewConnectionCallback(const NewConnectionCallback &cb)
    {
        newConnectionCallback_ = cb;
    };
    void listen();
    void disableAccepting();

    void setBeforeListenSockOptCallback(AcceptorSockOptCallback cb)
    {
        beforeListenSetSockOptCallback_ = std::move(cb);
    }

    void setAfterAcceptSockOptCallback(AcceptorSockOptCallback cb)
    {
        afterAcceptSetSockOptCallback_ = std::move(cb);
    }

  protected:
#ifndef _WIN32
    int idleFd_;
#endif
    Socket sock_;
    InetAddress addr_;
    EventLoop *loop_;
    NewConnectionCallback newConnectionCallback_;
    Channel acceptChannel_;
    void readCallback();
    AcceptorSockOptCallback beforeListenSetSockOptCallback_;
    AcceptorSockOptCallback afterAcceptSetSockOptCallback_;
};
}
