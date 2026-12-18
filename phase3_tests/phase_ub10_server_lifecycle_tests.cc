
#include <ultrantor/net/EventLoop.h>
#include <ultrantor/net/EventLoopThread.h>
#include <ultrantor/net/InetAddress.h>
#include <ultrantor/net/TcpServer.h>
#include <ultrantor/net/inner/Acceptor.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#if defined(__linux__)
#include <dirent.h>
#endif

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond)                                                     \
    do                                                                  \
    {                                                                   \
        ++g_checks;                                                     \
        if (!(cond))                                                    \
        {                                                               \
            ++g_failures;                                               \
            std::cerr << "FAIL phase_ub10_server_lifecycle " << __FILE__ \
                      << ":" << __LINE__ << "  " << #cond << "\n";      \
        }                                                               \
    } while (0)

namespace
{

#ifdef _WIN32
struct WinsockInit
{
    WinsockInit()
    {
        WSADATA data;
        WSAStartup(MAKEWORD(2, 2), &data);
    }
} winsockInit;
#endif

template <typename Fn>
void runSection(const char *name, Fn &&fn)
{
    try
    {
        fn();
    }
    catch (const std::exception &e)
    {
        ++g_checks;
        ++g_failures;
        std::cerr << "FAIL phase_ub10_server_lifecycle section " << name
                  << " threw: " << e.what() << "\n";
    }
    catch (...)
    {
        ++g_checks;
        ++g_failures;
        std::cerr << "FAIL phase_ub10_server_lifecycle section " << name
                  << " threw unknown exception\n";
    }
}

bool waitFlag(const std::atomic<bool> &flag, int timeoutMs)
{
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline)
    {
        if (flag.load(std::memory_order_acquire))
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return flag.load(std::memory_order_acquire);
}

int portOf(const std::string &ipPort)
{
    const size_t colon = ipPort.rfind(':');
    if (colon == std::string::npos)
        return 0;
    try
    {
        return std::stoi(ipPort.substr(colon + 1));
    }
    catch (...)
    {
        return 0;
    }
}

bool portRefused(int port)
{
    if (port <= 0)
        return false;
#ifdef _WIN32
    const SOCKET cs = ::socket(AF_INET, SOCK_STREAM, 0);
    if (cs == INVALID_SOCKET)
        return false;
    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<u_short>(port));
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const int rc =
        ::connect(cs, reinterpret_cast<struct sockaddr *>(&addr),
                  sizeof(addr));
    const int err = rc == 0 ? 0 : WSAGetLastError();
    ::closesocket(cs);
    if (rc == 0)
        return false;
    return err == WSAECONNREFUSED || err == WSAENOTCONN ||
           err == WSAECONNRESET;
#else
    const int cs = ::socket(AF_INET, SOCK_STREAM, 0);
    if (cs < 0)
        return false;
    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const int rc = ::connect(cs, reinterpret_cast<struct sockaddr *>(&addr),
                             sizeof(addr));
    const int savedErrno = errno;
    ::close(cs);
    if (rc == 0)
        return false;
    return savedErrno == ECONNREFUSED || savedErrno == ENOTCONN ||
           savedErrno == ENETUNREACH || savedErrno == ECONNRESET;
#endif
}

void acceptorOffLoopDestruction()
{
    ultrantor::EventLoopThread loopThread("ub10-acceptor");
    loopThread.run();
    ultrantor::EventLoop *loop = loopThread.getLoop();
    CHECK(loop != nullptr);
    if (loop == nullptr)
        return;

    {
        ultrantor::Acceptor acceptor(
            loop, ultrantor::InetAddress("127.0.0.1", 0));
        std::promise<void> listened;
        auto fut = listened.get_future();
        loop->runInLoop([&]() {
            acceptor.listen();
            listened.set_value();
        });
        CHECK(fut.wait_for(std::chrono::seconds(5)) ==
              std::future_status::ready);
    }

    std::atomic<bool> markerRan{false};
    loop->runInLoop([&]() { markerRan.store(true); });
    CHECK(waitFlag(markerRan, 5000));
}

void tcpServerOffLoopDestruction()
{
    ultrantor::EventLoopThread loopThread("ub10-server");
    loopThread.run();
    ultrantor::EventLoop *loop = loopThread.getLoop();
    CHECK(loop != nullptr);
    if (loop == nullptr)
        return;

    std::string ipPort;
    {
        ultrantor::TcpServer server(
            loop, ultrantor::InetAddress("127.0.0.1", 0), "ub10-offloop");
        server.start();
        std::atomic<bool> started{false};
        loop->runInLoop([&]() { started.store(true); });
        CHECK(waitFlag(started, 5000));
        ipPort = server.ipPort();
        CHECK(!ipPort.empty());
        CHECK(portOf(ipPort) > 0);
    }

    std::atomic<bool> markerRan{false};
    loop->runInLoop([&]() { markerRan.store(true); });
    CHECK(waitFlag(markerRan, 5000));

    const int port = portOf(ipPort);
    bool closed = false;
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline)
    {
        if (portRefused(port))
        {
            closed = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(closed);
}

#if defined(__linux__)
std::size_t countOpenFds()
{
    std::size_t count = 0;
    DIR *dir = ::opendir("/proc/self/fd");
    if (dir == nullptr)
        return static_cast<std::size_t>(-1);
    while (::readdir(dir) != nullptr)
        ++count;
    ::closedir(dir);
    return count;
}

void acceptCallbackThrowDoesNotLeakFd()
{
    ultrantor::EventLoopThread loopThread("ub10-throw");
    loopThread.run();
    ultrantor::EventLoop *loop = loopThread.getLoop();
    CHECK(loop != nullptr);
    if (loop == nullptr)
        return;

    std::atomic<int> throwCount{0};
    {
        ultrantor::Acceptor acceptor(
            loop, ultrantor::InetAddress("127.0.0.1", 0));
        acceptor.setNewConnectionCallback(
            [&throwCount](int, const ultrantor::InetAddress &) {
                ++throwCount;
                throw std::runtime_error("ub10: accept callback throws");
            });
        std::promise<void> listened;
        auto fut = listened.get_future();
        loop->runInLoop([&]() {
            acceptor.listen();
            listened.set_value();
        });
        CHECK(fut.wait_for(std::chrono::seconds(5)) ==
              std::future_status::ready);

        const std::size_t fdsBefore = countOpenFds();
        constexpr int kConnections = 20;
        const int port = portOf(acceptor.addr().toIpPort());
        CHECK(port > 0);
        for (int i = 0; i < kConnections && port > 0; ++i)
        {
            const int cs = ::socket(AF_INET, SOCK_STREAM, 0);
            CHECK(cs >= 0);
            if (cs < 0)
                break;
            struct sockaddr_in addr {};
            addr.sin_family = AF_INET;
            addr.sin_port = htons(static_cast<uint16_t>(port));
            addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            const int rc =
                ::connect(cs, reinterpret_cast<struct sockaddr *>(&addr),
                          sizeof(addr));
            CHECK(rc == 0 || errno == EINPROGRESS || errno == EWOULDBLOCK);
            ::close(cs);
        }
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::seconds(10);
        while (throwCount.load() < kConnections &&
               std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        CHECK(throwCount.load() == kConnections);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        const std::size_t fdsAfter = countOpenFds();
        CHECK(fdsBefore != static_cast<std::size_t>(-1));
        if (fdsBefore != static_cast<std::size_t>(-1))
        {
            const long long delta =
                static_cast<long long>(fdsAfter) -
                static_cast<long long>(fdsBefore);
            CHECK(delta <= 2);
        }
    }

    std::atomic<bool> markerRan{false};
    loop->runInLoop([&]() { markerRan.store(true); });
    CHECK(waitFlag(markerRan, 5000));
}
#endif

}

int main()
{
    runSection("acceptorOffLoopDestruction", acceptorOffLoopDestruction);
    runSection("tcpServerOffLoopDestruction", tcpServerOffLoopDestruction);
#if defined(__linux__)
    runSection("acceptCallbackThrowDoesNotLeakFd",
               acceptCallbackThrowDoesNotLeakFd);
#endif
    std::cout << "phase_ub10_server_lifecycle: " << g_checks << " checks, "
              << g_failures << " failures\n";
    return g_failures == 0 ? 0 : 1;
}