#pragma once

#include <chrono>
#include <mutex>

namespace drogon
{
class Clock
{
  public:
    virtual ~Clock() = default;

    virtual std::chrono::steady_clock::time_point now() const noexcept = 0;

    virtual std::chrono::system_clock::time_point systemNow() const noexcept
    {
        return std::chrono::system_clock::now();
    }
};
class SteadyClock : public Clock
{
  public:
    std::chrono::steady_clock::time_point now() const noexcept override
    {
        return std::chrono::steady_clock::now();
    }

    std::chrono::system_clock::time_point systemNow() const noexcept override
    {
        return std::chrono::system_clock::now();
    }

    static SteadyClock &instance() noexcept
    {
        static SteadyClock clock;
        return clock;
    }
};
class MockClock : public Clock
{
  public:
    MockClock()
        : steady_(std::chrono::steady_clock::now()),
          system_(std::chrono::system_clock::now())
    {
    }

    MockClock(std::chrono::steady_clock::time_point steady,
              std::chrono::system_clock::time_point system)
        : steady_(steady), system_(system)
    {
    }

    std::chrono::steady_clock::time_point now() const noexcept override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return steady_;
    }

    std::chrono::system_clock::time_point systemNow() const noexcept override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return system_;
    }
    template <typename Duration>
    void advanceFor(Duration duration)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        steady_ += std::chrono::duration_cast<
            std::chrono::steady_clock::duration>(duration);
        system_ += std::chrono::duration_cast<
            std::chrono::system_clock::duration>(duration);
    }

    void advance(std::chrono::milliseconds duration)
    {
        advanceFor(duration);
    }

    void setSteady(std::chrono::steady_clock::time_point timePoint)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        steady_ = timePoint;
    }

    void setSystem(std::chrono::system_clock::time_point timePoint)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        system_ = timePoint;
    }

    void reset() noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        steady_ = std::chrono::steady_clock::now();
        system_ = std::chrono::system_clock::now();
    }

  private:
    mutable std::mutex mutex_;
    std::chrono::steady_clock::time_point steady_;
    std::chrono::system_clock::time_point system_;
};

}
