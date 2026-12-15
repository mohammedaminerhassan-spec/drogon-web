#pragma once

#include <drogon/exports.h>
#include <drogon/JsonValue.h>
#include <ultrantor/utils/NonCopyable.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#if !defined(__cpp_lib_atomic_shared_ptr) || \
    __cpp_lib_atomic_shared_ptr < 201711L
#error "drogon::DynamicConfig requires C++20 std::atomic<std::shared_ptr<...>>"
#endif

namespace drogon
{
class DROGON_EXPORT DynamicConfig : public ultrantor::NonCopyable
{
  public:
    using Snapshot = std::shared_ptr<const JsonValue>;
    using ChangeCallback = std::function<void(const Snapshot &)>;
    using SubscriberId = uint64_t;

    static constexpr size_t kMaxFileBytes = 1024 * 1024;
    static std::shared_ptr<DynamicConfig> create(const std::string &filePath);

    ~DynamicConfig();
    DynamicConfig(const DynamicConfig &) = delete;
    DynamicConfig &operator=(const DynamicConfig &) = delete;
    DynamicConfig(DynamicConfig &&) = delete;
    DynamicConfig &operator=(DynamicConfig &&) = delete;
    Snapshot snapshot() const
    {
        return snapshot_.load();
    }
    const std::string &filePath() const noexcept
    {
        return filePath_;
    }
    std::string lastError() const;

    bool watching() const noexcept
    {
        return watcherRunning_.load();
    }
    uint64_t generation() const noexcept
    {
        return generation_.load();
    }
    std::string getString(std::string_view dottedPath,
                          std::string defaultValue) const;
    int64_t getInt(std::string_view dottedPath, int64_t defaultValue) const;
    uint64_t getUInt(std::string_view dottedPath,
                     uint64_t defaultValue) const;
    double getDouble(std::string_view dottedPath, double defaultValue) const;
    bool getBool(std::string_view dottedPath, bool defaultValue) const;
    bool contains(std::string_view dottedPath) const;
    SubscriberId onChange(ChangeCallback callback);
    void unsubscribe(SubscriberId id);
    bool reloadNow();

    void start();
    void stop();

  private:
    explicit DynamicConfig(std::string filePath);

    bool loadInitial(std::string &errorOut);
    bool reloadFromDisk();
    void notifySubscribers(const Snapshot &snap);
    void watcherLoop();
    void setLastError(std::string error);

    std::string filePath_;
    std::string dirPath_;
    std::string baseName_;

    std::atomic<std::shared_ptr<const JsonValue>> snapshot_;
    std::atomic<uint64_t> generation_{0};

    mutable std::mutex errorMutex_;
    std::string lastError_;

    mutable std::mutex subscribersMutex_;
    std::unordered_map<SubscriberId, ChangeCallback> subscribers_;
    SubscriberId nextSubscriberId_{0};

    std::recursive_mutex reloadMutex_;

    mutable std::mutex lifecycleMutex_;
    std::thread watcherThread_;
    std::atomic<bool> watcherRunning_{false};
    std::atomic<bool> stopRequested_{false};
};
}
