#pragma once
#if defined(__linux__)
#include <array>
#include <chrono>
#include <cstdint>
#include <system_error>
#include <cerrno>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>

namespace drogonx::net {
// Linux epoll reactor. Registration objects are caller-owned and must remain
// alive until remove() completes. Register/modify/remove/run_once belong to the
// owning event-loop thread; wake() may be called from another thread.
class EpollReactor final {
public:
    using Callback = void (*)(void *, int, std::uint32_t) noexcept;
    struct Registration { int fd{-1}; Callback callback{nullptr}; void *context{nullptr}; };

    EpollReactor() {
        epoll_fd_ = ::epoll_create1(EPOLL_CLOEXEC);
        if (epoll_fd_ < 0)
            throw std::system_error(errno, std::generic_category(), "epoll_create1");
        wake_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (wake_fd_ < 0) {
            const int error = errno;
            ::close(epoll_fd_);
            epoll_fd_ = -1;
            throw std::system_error(error, std::generic_category(), "eventfd");
        }
        epoll_event event{};
        event.events = EPOLLIN;
        event.data.ptr = nullptr;
        if (::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, wake_fd_, &event) != 0) {
            const int error = errno;
            ::close(wake_fd_);
            ::close(epoll_fd_);
            wake_fd_ = epoll_fd_ = -1;
            throw std::system_error(error, std::generic_category(), "epoll_ctl wake fd");
        }
    }
    ~EpollReactor() {
        if (wake_fd_ >= 0) ::close(wake_fd_);
        if (epoll_fd_ >= 0) ::close(epoll_fd_);
    }
    EpollReactor(const EpollReactor &) = delete;
    EpollReactor &operator=(const EpollReactor &) = delete;

    [[nodiscard]] bool add(Registration &registration, std::uint32_t events) noexcept {
        if (registration.fd < 0 || registration.callback == nullptr) return false;
        epoll_event event{};
        event.events = events;
        event.data.ptr = &registration;
        return ::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, registration.fd, &event) == 0;
    }
    [[nodiscard]] bool modify(Registration &registration, std::uint32_t events) noexcept {
        epoll_event event{};
        event.events = events;
        event.data.ptr = &registration;
        return ::epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, registration.fd, &event) == 0;
    }
    [[nodiscard]] bool remove(Registration &registration) noexcept {
        return ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, registration.fd, nullptr) == 0;
    }
    void wake() noexcept {
        const std::uint64_t one = 1;
        const auto ignored = ::write(wake_fd_, &one, sizeof(one));
        (void)ignored;
    }
    [[nodiscard]] int run_once(std::chrono::milliseconds timeout) noexcept {
        const auto count = timeout.count();
        const int ms = count > 2147483647LL ? 2147483647 :
                       count < -1 ? -1 : static_cast<int>(count);
        const int ready = ::epoll_wait(epoll_fd_, events_.data(),
            static_cast<int>(events_.size()), ms);
        if (ready < 0) return errno == EINTR ? 0 : -1;
        int dispatched = 0;
        for (int i = 0; i < ready; ++i) {
            auto *registration = static_cast<Registration *>(
                events_[static_cast<std::size_t>(i)].data.ptr);
            if (registration == nullptr) {
                std::uint64_t value = 0;
                while (::read(wake_fd_, &value, sizeof(value)) > 0) {}
                continue;
            }
            registration->callback(registration->context, registration->fd,
                events_[static_cast<std::size_t>(i)].events);
            ++dispatched;
        }
        return dispatched;
    }
private:
    int epoll_fd_{-1};
    int wake_fd_{-1};
    std::array<epoll_event, 256> events_{};
};
} // namespace drogonx::net
#endif // __linux__
