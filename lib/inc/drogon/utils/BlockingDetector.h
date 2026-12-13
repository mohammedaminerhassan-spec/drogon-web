#pragma once

#include <chrono>
#include <cstddef>
#include <functional>
#include <utility>

#if defined(DROGON_ENABLE_BLOCKING_DETECTOR) && \
    DROGON_ENABLE_BLOCKING_DETECTOR

#include <trantor/net/EventLoop.h>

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
    trantor::EventLoop *loop{nullptr};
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
}  // namespace detail

// RAII guard that detects a blocked event loop thread (development aid).
//
// Construct a StallGuard at the top of work that runs on an event loop
// thread. While the guard is alive the registry holds an entry keyed by
// the loop returned from EventLoop::getEventLoopOfCurrentThread() at
// construction time; a guard constructed off a loop thread is a no-op.
// Call checkForStalledEventLoops() periodically (for example from a
// runEvery timer on another loop, or from a watchdog thread); for every
// guard whose elapsed time exceeds its threshold and that has not been
// reported yet, the callback is invoked once with the elapsed time.
//
// Threading contract for the callback: it is invoked by whichever thread
// calls checkForStalledEventLoops(), never by the possibly blocked loop
// thread. The callback must therefore be safe to run on that thread and
// must return promptly, typically by logging. Exceptions escaping the
// callback are swallowed so a faulty callback cannot break the checker.
//
// Build with DROGON_ENABLE_BLOCKING_DETECTOR=ON to enable this detector.
class StallGuard
{
  public:
    StallGuard()
        : StallGuard(std::chrono::milliseconds{100}, {})
    {
    }

    explicit StallGuard(std::chrono::milliseconds threshold) noexcept
        : StallGuard(threshold, {})
    {
    }

    StallGuard(
        std::chrono::milliseconds threshold,
        std::function<void(std::chrono::milliseconds)> callback) noexcept
    {
        auto *loop = trantor::EventLoop::getEventLoopOfCurrentThread();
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

// Invokes the callback of every registered guard that has exceeded its
// threshold and has not been reported yet. Each guard is reported at most
// once while it stays registered. Safe to call from any thread.
inline void checkForStalledEventLoops() noexcept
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
            // A throwing callback must not break the checker thread.
        }
    }
}

inline std::size_t activeStallGuards() noexcept
{
    auto &registry = detail::stallRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    return registry.entries.size();
}

}  // namespace drogon

#else

namespace drogon
{

// No-op StallGuard used when DROGON_ENABLE_BLOCKING_DETECTOR is not
// defined. The API matches the enabled version so call sites do not need
// preprocessor guards.
class StallGuard
{
  public:
    StallGuard() noexcept = default;

    explicit StallGuard(std::chrono::milliseconds /*threshold*/) noexcept
    {
    }

    StallGuard(
        std::chrono::milliseconds /*threshold*/,
        std::function<void(std::chrono::milliseconds)> /*callback*/) noexcept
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

}  // namespace drogon

#endif
