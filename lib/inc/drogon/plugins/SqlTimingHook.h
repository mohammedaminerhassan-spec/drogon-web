#pragma once

#include <drogon/exports.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
namespace drogon
{
namespace plugin
{

struct SqlTimingSample
{
    std::string clientName;
    std::string statement;
    std::chrono::duration<double, std::milli> durationMilliSeconds{0};
    bool ok{false};
};

class DROGON_EXPORT SqlTimingSink
{
  public:
    virtual ~SqlTimingSink() = default;
    virtual void record(const SqlTimingSample &sample) = 0;
};
class DROGON_EXPORT SqlTimingHookRegistry
{
  public:
    SqlTimingHookRegistry() = default;
    static SqlTimingHookRegistry &instance();

    void setSink(std::shared_ptr<SqlTimingSink> sink);
    void clearSink();
    std::shared_ptr<SqlTimingSink> sink() const;
    // Lock-free fast-path check for hot callers (e.g. DbClientImpl):
    // advisory only, record() re-validates under the mutex.
    bool hasSink() const noexcept
    {
        return hasSink_.load(std::memory_order_relaxed);
    }
    void record(std::string_view clientName,
                std::string_view statement,
                std::chrono::duration<double, std::milli> duration,
                bool ok) const;

  private:
    mutable std::mutex mutex_;
    std::shared_ptr<SqlTimingSink> sink_;
    std::atomic<bool> hasSink_{false};
};

inline SqlTimingHookRegistry &sqlTimingHook()
{
    return SqlTimingHookRegistry::instance();
}

}
}
