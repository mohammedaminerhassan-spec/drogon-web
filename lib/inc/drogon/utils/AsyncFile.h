#pragma once

// userver::fs-style non-blocking file I/O for drogon: blocking
// read/stat work runs on a small dedicated worker pool so disk
// latency never stalls an event loop. Completions are delivered on
// the configured EventLoop (queueInLoop), or inline on the worker
// thread when no loop was supplied (callback API only — coroutine
// wrappers require a loop).
//
// io_uring file operations are not used by this implementation;
// the bounded pool provides the same non-blocking guarantee for
// event loops with portable semantics everywhere. RSS/CPU cost is
// a fixed small thread count, independent of connection count.

#include <drogon/exports.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace trantor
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
    // data is valid only for the duration of the callback.
    using ReadCallback =
        std::function<void(std::string_view data, std::string error)>;
    using StatCallback = std::function<void(
        std::optional<AsyncFileStat> stat, std::string error)>;

    // workerCount == 0 selects min(4, hardware_concurrency) workers.
    explicit AsyncFile(trantor::EventLoop *loop = nullptr,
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

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::size_t workerCount_{0};
};

}  // namespace utils
}  // namespace drogon

#if defined(__cpp_impl_coroutine)
#include <drogon/utils/coroutine.h>

namespace drogon
{
namespace utils
{

// Coroutine wrappers. The awaiter resumes on the AsyncFile's loop;
// constructing AsyncFile without a loop makes these wait forever on
// completion delivery — pass a loop for coroutine use.
Task<std::string> asyncReadAll(AsyncFile &file, std::string path);
Task<std::string> asyncReadRange(AsyncFile &file,
                                 std::string path,
                                 uint64_t offset,
                                 std::size_t length);
Task<std::optional<AsyncFileStat>> asyncStat(AsyncFile &file,
                                             std::string path);

}  // namespace utils
}  // namespace drogon
#endif
