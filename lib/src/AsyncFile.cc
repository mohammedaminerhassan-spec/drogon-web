#include <drogon/utils/AsyncFile.h>

#include <ultrantor/net/EventLoop.h>
#include <ultrantor/utils/Logger.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <queue>
#include <stdexcept>
#include <thread>
#include <utility>

namespace drogon
{
namespace utils
{

struct AsyncFile::Impl
{
    ultrantor::EventLoop *loop{nullptr};
    std::mutex mutex;
    std::condition_variable cv;
    std::queue<std::function<void()>> jobs;
    bool stopping{false};
    std::vector<std::thread> workers;
    // Hard ceiling for readAll/readRange payloads so a huge or
    // attacker-influenced size cannot exhaust memory from a worker thread
    // (bad_alloc escaping the thread entry function would terminate).
    // Default 1 GiB; adjustable via AsyncFile::setMaxReadBytes.
    std::atomic<std::size_t> maxReadBytes{1ull << 30};

    bool enqueue(std::function<void()> &job)
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (stopping)
                return false;
            jobs.push(job);
        }
        cv.notify_one();
        return true;
    }

    void workerLoop()
    {
        for (;;)
        {
            std::function<void()> job;
            {
                std::unique_lock<std::mutex> lock(mutex);
                cv.wait(lock, [this] { return stopping || !jobs.empty(); });
                if (stopping && jobs.empty())
                    return;
                job = std::move(jobs.front());
                jobs.pop();
            }
            // An exception escaping a thread entry function calls
            // std::terminate; jobs run user callbacks and may throw
            // (bad_alloc, user code), so contain them here.
            try
            {
                job();
            }
            catch (const std::exception &e)
            {
                LOG_ERROR << "AsyncFile worker job threw: " << e.what();
            }
            catch (...)
            {
                LOG_ERROR << "AsyncFile worker job threw an unknown exception";
            }
        }
    }
    void deliver(std::function<void()> deliver)
    {
        if (loop != nullptr)
            loop->queueInLoop(std::move(deliver));
        else
            deliver();
    }
};

AsyncFile::AsyncFile(ultrantor::EventLoop *loop, std::size_t workerCount)
    : impl_(std::make_unique<Impl>())
{
    impl_->loop = loop;
    if (workerCount == 0)
    {
        const unsigned hc = std::thread::hardware_concurrency();
        workerCount = hc == 0 ? 2 : static_cast<std::size_t>((std::min)(4u, hc));
    }
    workerCount_ = workerCount;
    impl_->workers.reserve(workerCount);
    for (std::size_t i = 0; i < workerCount; ++i)
        impl_->workers.emplace_back([this] { impl_->workerLoop(); });
}

AsyncFile::~AsyncFile()
{
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->stopping = true;
    }
    impl_->cv.notify_all();
    for (auto &worker : impl_->workers)
    {
        if (worker.joinable())
            worker.join();
    }
}

void AsyncFile::setMaxReadBytes(std::size_t bytes)
{
    impl_->maxReadBytes.store(bytes, std::memory_order_relaxed);
}

void AsyncFile::readAll(std::string path, ReadCallback callback)
{
    auto callbackCopy = callback;
    std::function<void()> job =
        [this, path = std::move(path),
         callback = std::move(callback)]() mutable {
            std::string data;
            std::string error;
            std::FILE *fp = std::fopen(path.c_str(), "rb");
            if (fp == nullptr)
            {
                error = "cannot open file: " + path;
            }
            else
            {
                const std::size_t maxBytes =
                    impl_->maxReadBytes.load(std::memory_order_relaxed);
                bool tooLarge = false;
                if (std::fseek(fp, 0, SEEK_END) == 0)
                {
                    const long size = std::ftell(fp);
                    if (size > 0)
                    {
                        if (static_cast<std::size_t>(size) > maxBytes)
                            tooLarge = true;
                        else
                            data.reserve(static_cast<std::size_t>(size));
                    }
                }
                if (!tooLarge)
                {
                    std::rewind(fp);
                    char buffer[8192];
                    size_t n = 0;
                    while ((n = std::fread(buffer, 1, sizeof(buffer), fp)) > 0)
                    {
                        // The file may have grown since the size probe.
                        if (data.size() + n > maxBytes)
                        {
                            tooLarge = true;
                            break;
                        }
                        data.append(buffer, n);
                    }
                }
                if (tooLarge)
                {
                    error = "file exceeds the max read limit of " +
                            std::to_string(maxBytes) + " bytes: " + path;
                }
                else if (std::ferror(fp) != 0)
                {
                    error = "read failed: " + path;
                }
                std::fclose(fp);
            }
            impl_->deliver(
                [cb = std::move(callback), data = std::move(data),
                 error = std::move(error)]() mutable {
                    if (cb)
                        cb(std::string_view(data), std::move(error));
                });
        };
    if (!impl_->enqueue(job))
    {
        impl_->deliver([cb = std::move(callbackCopy)]() mutable {
            if (cb)
                cb("", "AsyncFile is stopping");
        });
    }
}

void AsyncFile::readRange(std::string path,
                          uint64_t offset,
                          std::size_t length,
                          ReadCallback callback)
{
    auto callbackCopy = callback;
    std::function<void()> job =
        [this, path = std::move(path), offset, length,
         callback = std::move(callback)]() mutable {
        std::string data;
        std::string error;
        const std::size_t maxBytes =
            impl_->maxReadBytes.load(std::memory_order_relaxed);
        std::ifstream in(path, std::ios::binary);
        if (!in)
        {
            error = "cannot open file: " + path;
        }
        else if (length > maxBytes)
        {
            // Refuse absurd ranges instead of attempting a huge resize,
            // which would throw bad_alloc on the worker thread.
            error = "range length exceeds the max read limit of " +
                    std::to_string(maxBytes) + " bytes";
        }
        else
        {
            in.seekg(static_cast<std::streamoff>(offset));
            data.resize(length);
            in.read(data.data(), static_cast<std::streamsize>(length));
            data.resize(static_cast<std::size_t>(in.gcount()));
            if (in.bad())
                error = "read failed: " + path;
        }
        impl_->deliver(
            [cb = std::move(callback), data = std::move(data),
             error = std::move(error)]() mutable {
                cb(std::string_view(data), std::move(error));
            });
        };
    if (!impl_->enqueue(job))
    {
        impl_->deliver([cb = std::move(callbackCopy)]() mutable {
            if (cb)
                cb("", "AsyncFile is stopping");
        });
    }
}

void AsyncFile::stat(std::string path, StatCallback callback)
{
    auto callbackCopy = callback;
    std::function<void()> job =
        [this, path = std::move(path),
         callback = std::move(callback)]() mutable {
        std::optional<AsyncFileStat> result;
        std::string error;
        std::error_code ec;
        const auto status = std::filesystem::status(path, ec);
        if (ec)
        {
            error = "stat failed: " + path;
        }
        else
        {
            AsyncFileStat stat;
            stat.isDirectory = std::filesystem::is_directory(status);
            if (std::filesystem::is_regular_file(status))
                stat.size = std::filesystem::file_size(path, ec);
            std::error_code timeEc;
            const auto mtime =
                std::filesystem::last_write_time(path, timeEc);
            if (!timeEc)
            {
                stat.modifiedTimeUs =
                    std::chrono::duration_cast<std::chrono::microseconds>(
                        mtime.time_since_epoch())
                        .count();
            }
            result = stat;
        }
        impl_->deliver(
            [cb = std::move(callback), result = std::move(result),
             error = std::move(error)]() mutable {
                cb(std::move(result), std::move(error));
            });
        };
    if (!impl_->enqueue(job))
    {
        impl_->deliver([cb = std::move(callbackCopy)]() mutable {
            if (cb)
                cb(std::nullopt, "AsyncFile is stopping");
        });
    }
}

#if defined(__cpp_impl_coroutine)
namespace
{
struct ReadAwaiter : drogon::CallbackAwaiter<std::string>
{
    AsyncFile *file{nullptr};
    std::string path;
    uint64_t offset{0};
    std::size_t length{0};
    bool useRange{false};
    std::coroutine_handle<> handle{};

    void await_suspend(std::coroutine_handle<> h)
    {
        handle = h;
        auto complete = [this](std::string_view data, std::string error) {
            if (!error.empty())
            {
                setException(std::make_exception_ptr(
                    std::runtime_error(std::move(error))));
            }
            else
            {
                setValue(std::string(data));
            }
            handle.resume();
        };
        if (useRange)
            file->readRange(path, offset, length, std::move(complete));
        else
            file->readAll(path, std::move(complete));
    }
};
}

Task<std::string> asyncReadAll(AsyncFile &file, std::string path)
{
    ReadAwaiter awaiter;
    awaiter.file = &file;
    awaiter.path = std::move(path);
    co_return co_await awaiter;
}

Task<std::string> asyncReadRange(AsyncFile &file,
                                 std::string path,
                                 uint64_t offset,
                                 std::size_t length)
{
    ReadAwaiter awaiter;
    awaiter.file = &file;
    awaiter.path = std::move(path);
    awaiter.offset = offset;
    awaiter.length = length;
    awaiter.useRange = true;
    co_return co_await awaiter;
}

Task<std::optional<AsyncFileStat>> asyncStat(AsyncFile &file,
                                             std::string path)
{
    struct StatAwaiter
        : drogon::CallbackAwaiter<std::optional<AsyncFileStat>>
    {
        AsyncFile *file{nullptr};
        std::string path;
        std::coroutine_handle<> handle{};

        void await_suspend(std::coroutine_handle<> h)
        {
            handle = h;
            file->stat(path,
                       [this](std::optional<AsyncFileStat> result,
                              std::string error) {
                           if (!error.empty())
                           {
                               setException(std::make_exception_ptr(
                                   std::runtime_error(std::move(error))));
                           }
                           else
                           {
                               setValue(std::move(result));
                           }
                           handle.resume();
                       });
        }
    };
    StatAwaiter awaiter;
    awaiter.file = &file;
    awaiter.path = std::move(path);
    co_return co_await awaiter;
}
#endif

}
}
