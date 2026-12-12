#include "Poller.h"
#include "poller/EpollPoller.h"
using namespace trantor;
Poller *Poller::newPoller(EventLoop *loop)
{
    return new EpollPoller(loop);
}
