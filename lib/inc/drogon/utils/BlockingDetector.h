#pragma once

#include <chrono>
#include <cstddef>
#include <functional>
#include <utility>

#if defined(DROGON_ENABLE_BLOCKING_DETECTOR) && \
    DROGON_ENABLE_BLOCKING_DETECTOR

#include <ultrantor/net/EventLoop.h>

#include <algorithm>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

namespace drogon
{
namespace detail
{
struct StallEntry
{
    uint64_t id{0};
    ultrantor::EventLoop *loop{nullptr};
    std::chrono::steady_clock::time_point start{};
    std::chrono::milliseconds threshold{0};
    std::function<void(std::chrono::milliseconds)> callback;
    bool reported{false};
};

struct StallRegistry
{
    std::mutex mutex;
    std::vector<StallEntry> entries;
    uint64_t nextId{1};
};

inline StallRegistry &stallRegistry()
{
    static StallRegistry registry;
    return registry;
}
}
class StallGuard
{
  public:
    StallGuard()
        : StallGuard(std::chrono::milliseconds{100}, {})
    {
    }

    // Not noexcept: registration pushes onto a std::vector, which can throw
    // std::bad_alloc. Marking these noexcept would turn that into a
    // std::terminate instead of a catchable error.
    explicit StallGuard(std::chrono::milliseconds threshold)
        : StallGuard(threshold, {})
    {
    }

    StallGuard(
        std::chrono::milliseconds threshold,
        std::function<void(std::chrono::milliseconds)> callback)
    {
        auto *loop = ultrantor::EventLoop::getEventLoopOfCurrentThread();
        if (loop == nullptr)
            return;
        auto &registry = detail::stallRegistry();
        std::lock_guard<std::mutex> lock(registry.mutex);
        id_ = registry.nextId++;
        detail::StallEntry entry;
        entry.id = id_;
        entry.loop = loop;
        entry.start = std::chrono::steady_clock::now();
        entry.threshold = threshold;
        entry.callback = std::move(callback);
        registry.entries.push_back(std::move(entry));
        active_ = true;
    }

    StallGuard(const StallGuard &) = delete;
    StallGuard &operator=(const StallGuard &) = delete;

    StallGuard(StallGuard &&other) noexcept : id_(other.id_), active_(other.active_)
    {
        other.id_ = 0;
        other.active_ = false;
    }

    StallGuard &operator=(StallGuard &&other) noexcept
    {
        if (this == &other)
            return *this;
        releaseEntry();
        id_ = other.id_;
        active_ = other.active_;
        other.id_ = 0;
        other.active_ = false;
        return *this;
    }

    ~StallGuard()
    {
        releaseEntry();
    }

    bool active() const noexcept
    {
        return active_;
    }

  private:
    void releaseEntry() noexcept
    {
        if (!active_)
            return;
        active_ = false;
        auto &registry = detail::stallRegistry();
        std::lock_guard<std::mutex> lock(registry.mutex);
        auto &entries = registry.entries;
        entries.erase(std::remove_if(entries.begin(),
                                     entries.end(),
                                     [this](const detail::StallEntry &entry) {
                                         return entry.id == id_;
                                     }),
                      entries.end());
        id_ = 0;
    }

    uint64_t id_{0};
    bool active_{false};
};
// Not noexcept: building the due-list allocates (std::vector::push_back can
// throw std::bad_alloc).
inline void checkForStalledEventLoops()
{
    struct Due
    {
        std::function<void(std::chrono::milliseconds)> callback;
        std::chrono::milliseconds elapsed{0};
    };
    std::vector<Due> due;
    {
        auto &registry = detail::stallRegistry();
        const auto now = std::chrono::steady_clock::now();
        std::lock_guard<std::mutex> lock(registry.mutex);
        for (auto &entry : registry.entries)
        {
            if (entry.reported)
                continue;
            const auto elapsed =
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    now - entry.start);
            if (elapsed > entry.threshold)
            {
                entry.reported = true;
                due.push_back(Due{entry.callback, elapsed});
            }
        }
    }
    for (auto &item : due)
    {
        if (!item.callback)
            continue;
        try
        {
            item.callback(item.elapsed);
        }
        catch (...)
        {
        }
    }
}

inline std::size_t activeStallGuards() noexcept
{
    auto &registry = detail::stallRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    return registry.entries.size();
}

}

#else

namespace drogon
{
class StallGuard
{
  public:
    StallGuard() noexcept = default;

    explicit StallGuard(std::chrono::milliseconds ) noexcept
    {
    }

    StallGuard(
        std::chrono::milliseconds ,
        std::function<void(std::chrono::milliseconds)> ) noexcept
    {
    }

    StallGuard(const StallGuard &) = delete;
    StallGuard &operator=(const StallGuard &) = delete;
    StallGuard(StallGuard &&) noexcept = default;
    StallGuard &operator=(StallGuard &&) noexcept = default;
    ~StallGuard() = default;

    bool active() const noexcept
    {
        return false;
    }
};

inline void checkForStalledEventLoops() noexcept
{
}

inline std::size_t activeStallGuards() noexcept
{
    return 0;
}

}

#endif
