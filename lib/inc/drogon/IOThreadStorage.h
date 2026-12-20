#pragma once

#include <drogon/HttpAppFramework.h>
#include <ultrantor/utils/NonCopyable.h>
#include <ultrantor/utils/Logger.h>
#include <atomic>
#include <memory>
#include <vector>
#include <limits>
#include <functional>

namespace drogon
{
template <typename C>
class IOThreadStorage : public ultrantor::NonCopyable
{
  public:
    using ValueType = C;
    using InitCallback = std::function<void(ValueType &, size_t)>;

    template <typename... Args>
    IOThreadStorage(Args &&...args)
    {
        static_assert(std::is_constructible<C, Args &&...>::value,
                      "Unable to construct storage with given signature");
        size_t numThreads = app().getThreadNum();
        assert(numThreads > 0 &&
               numThreads != (std::numeric_limits<size_t>::max)());
        storage_.reserve(numThreads + 1);

        for (size_t i = 0; i <= numThreads; ++i)
        {
            storage_.emplace_back(std::forward<Args>(args)...);
        }
    }

    void init(const InitCallback &initCB)
    {
        for (size_t i = 0; i < storage_.size(); ++i)
        {
            initCB(storage_[i], i);
        }
    }
    inline ValueType &getThreadData()
    {
        size_t idx = validatedIndex();
        return storage_[idx];
    }

    inline const ValueType &getThreadData() const
    {
        size_t idx = validatedIndex();
        return storage_[idx];
    }
    inline void setThreadData(const ValueType &newData)
    {
        size_t idx = validatedIndex();
        storage_[idx] = newData;
    }

    inline void setThreadData(ValueType &&newData)
    {
        size_t idx = validatedIndex();
        storage_[idx] = std::move(newData);
    }

    inline ValueType *operator->()
    {
        size_t idx = validatedIndex();
        return &storage_[idx];
    }

    inline ValueType &operator*()
    {
        return getThreadData();
    }

    inline const ValueType *operator->() const
    {
        size_t idx = validatedIndex();
        return &storage_[idx];
    }

    inline const ValueType &operator*() const
    {
        return getThreadData();
    }

  private:
    // Returns a valid index into storage_. Threads without an event loop
    // (e.g. async-handler-pool workers) get SIZE_MAX from
    // getCurrentThreadIndex(); indexing storage_ with that would be
    // out-of-bounds UB in release builds (where the assert is compiled out).
    // Fall back to the main-loop slot (last entry) and log once. That slot is
    // still shared across such threads (a data race), but it is bounded and
    // visible rather than corrupting memory. Legitimate I/O-thread and
    // main-thread access always yields an in-range index and never hits this.
    size_t validatedIndex() const
    {
        size_t idx = app().getCurrentThreadIndex();
        if (idx < storage_.size())
            return idx;
        static std::atomic<bool> warned{false};
        if (!warned.exchange(true, std::memory_order_relaxed))
        {
            LOG_ERROR << "IOThreadStorage accessed from a non-I/O thread "
                         "(thread index "
                      << idx << ", storage has " << storage_.size()
                      << " slots); falling back to the main-loop slot, which "
                         "is racy if done concurrently";
        }
        return storage_.empty() ? 0 : storage_.size() - 1;
    }

    std::vector<ValueType> storage_;
};

inline ultrantor::EventLoop *getIOThreadStorageLoop(size_t index) noexcept(false)
{
    if (index > drogon::app().getThreadNum())
    {
        throw std::out_of_range("Event loop index is out of range");
    }
    if (index == drogon::app().getThreadNum())
        return drogon::app().getLoop();
    return drogon::app().getIOLoop(index);
}
}
