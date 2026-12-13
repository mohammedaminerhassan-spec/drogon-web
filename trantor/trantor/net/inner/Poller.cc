#include "Poller.h"
#include "poller/EpollPoller.h"
#if defined(__linux__) && defined(TRANTOR_USE_IO_URING)
#include "poller/IoUringPoller.h"
#include <cstdlib>
#include <cstring>
#endif
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || \
    defined(__NetBSD__) || defined(__DragonFly__)
#include "poller/KqueuePoller.h"
#endif
#if !defined(_WIN32) && !defined(__linux__)
#include "poller/PollPoller.h"
#endif
using namespace trantor;
namespace
{
#if defined(__linux__) && defined(TRANTOR_USE_IO_URING)
bool ioUringRequestedByEnvironment()
{
    const char *value = std::getenv("TRANTOR_USE_IO_URING");
    if (value == nullptr)
        return false;
    return std::strcmp(value, "1") == 0 || std::strcmp(value, "true") == 0 ||
           std::strcmp(value, "TRUE") == 0 || std::strcmp(value, "on") == 0 ||
           std::strcmp(value, "ON") == 0 || std::strcmp(value, "yes") == 0 ||
           std::strcmp(value, "YES") == 0;
}
#endif
}
Poller *Poller::newPoller(EventLoop *loop)
{
#if defined(__linux__) && defined(TRANTOR_USE_IO_URING)
    if (ioUringRequestedByEnvironment())
    {
        auto *poller = new IoUringPoller(loop);
        if (poller->isValid())
            return poller;
        delete poller;
    }
#endif
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || \
    defined(__NetBSD__) || defined(__DragonFly__)
    {
        auto *poller = new KqueuePoller(loop);
        if (poller->isValid())
            return poller;
        delete poller;
        return new PollPoller(loop);
    }
#elif !defined(_WIN32) && !defined(__linux__)
    return new PollPoller(loop);
#else
    return new EpollPoller(loop);
#endif
}
