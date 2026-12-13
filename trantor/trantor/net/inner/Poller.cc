#include "Poller.h"
#include "poller/EpollPoller.h"
#if defined(__linux__) && defined(TRANTOR_USE_IO_URING)
#include "poller/IoUringPoller.h"
#include <cstdlib>
#include <cstring>
#endif
using namespace trantor;
namespace
{
#if defined(__linux__) && defined(TRANTOR_USE_IO_URING)
bool ioUringRequestedByEnvironment()
{
    // Runtime opt-in: TRANTOR_USE_IO_URING=1|true|on|yes selects
    // the io_uring poller when this build linked liburing.
    // Anything else (including unset) keeps the proven epoll
    // default, so merely linking liburing changes no behaviour.
    const char *value = std::getenv("TRANTOR_USE_IO_URING");
    if (value == nullptr)
        return false;
    return std::strcmp(value, "1") == 0 || std::strcmp(value, "true") == 0 ||
           std::strcmp(value, "TRUE") == 0 || std::strcmp(value, "on") == 0 ||
           std::strcmp(value, "ON") == 0 || std::strcmp(value, "yes") == 0 ||
           std::strcmp(value, "YES") == 0;
}
#endif
}  // namespace
Poller *Poller::newPoller(EventLoop *loop)
{
#if defined(__linux__) && defined(TRANTOR_USE_IO_URING)
    if (ioUringRequestedByEnvironment())
    {
        // Safe to fall back here: no channel can be registered
        // yet because the EventLoop creates its wakeup and timer
        // channels only after this factory returns.
        auto *poller = new IoUringPoller(loop);
        if (poller->isValid())
            return poller;
        delete poller;
    }
#endif
    return new EpollPoller(loop);
}
