#include "Poller.h"
#include "poller/EpollPoller.h"
#if defined(__linux__) && defined(ULTRANTOR_USE_IO_URING)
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
using namespace ultrantor;
namespace
{
#if defined(__linux__) && defined(ULTRANTOR_USE_IO_URING)
// This poller is only compiled in when DROGON_USE_IO_URING is on, so
// building with the option is the opt-in. The environment variable is
// an emergency opt-out (ULTRANTOR_USE_IO_URING=0/false/off/no), and
// newPoller() still falls back to epoll when the ring is invalid.
bool ioUringDisabledByEnvironment()
{
    const char *value = std::getenv("ULTRANTOR_USE_IO_URING");
    if (value == nullptr)
        return false;
    return std::strcmp(value, "0") == 0 || std::strcmp(value, "false") == 0 ||
           std::strcmp(value, "FALSE") == 0 ||
           std::strcmp(value, "off") == 0 ||
           std::strcmp(value, "OFF") == 0 || std::strcmp(value, "no") == 0 ||
           std::strcmp(value, "NO") == 0;
}
#endif
}
Poller *Poller::newPoller(EventLoop *loop)
{
#if defined(__linux__) && defined(ULTRANTOR_USE_IO_URING)
    if (!ioUringDisabledByEnvironment())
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
