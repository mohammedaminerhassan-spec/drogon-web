#pragma once
#include <drogon/exports.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ultrantor
{
class EventLoop;
}

namespace drogon
{
namespace utils
{

struct AsyncFileStat
{
    uint64_t size{0};
    bool isDirectory{false};
    int64_t modifiedTimeUs{0};
};

class DROGON_EXPORT AsyncFile
{
  public:
    using ReadCallback =
        std::function<void(std::string_view data, std::string error)>;
    using StatCallback = std::function<void(
        std::optional<AsyncFileStat> stat, std::string error)>;
    explicit AsyncFile(ultrantor::EventLoop *loop = nullptr,
                       std::size_t workerCount = 0);
    ~AsyncFile();

    AsyncFile(const AsyncFile &) = delete;
    AsyncFile &operator=(const AsyncFile &) = delete;

    void readAll(std::string path, ReadCallback callback);
    void readRange(std::string path,
                   uint64_t offset,
                   std::size_t length,
                   ReadCallback callback);
    void stat(std::string path, StatCallback callback);

    std::size_t workerCount() const
    {
        return workerCount_;
    }

    // Hard ceiling (in bytes) for readAll/readRange payloads. Reads that
    // would exceed it fail through the callback's error string instead of
    // allocating unbounded memory. Default: 1 GiB. Additive API; stored
    // atomically, safe to call while reads are in flight.
    void setMaxReadBytes(std::size_t bytes);

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::size_t workerCount_{0};
};

}
}

#if defined(__cpp_impl_coroutine)
#include <drogon/utils/coroutine.h>

namespace drogon
{
namespace utils
{
Task<std::string> asyncReadAll(AsyncFile &file, std::string path);
Task<std::string> asyncReadRange(AsyncFile &file,
                                 std::string path,
                                 uint64_t offset,
                                 std::size_t length);
Task<std::optional<AsyncFileStat>> asyncStat(AsyncFile &file,
                                             std::string path);

}
}
#endif
