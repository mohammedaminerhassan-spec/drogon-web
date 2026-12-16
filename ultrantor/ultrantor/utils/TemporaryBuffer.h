#pragma once

#include <ultrantor/utils/NonCopyable.h>
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstring>
#include <memory>
#include <new>
#include <string_view>
#include <utility>
#include <vector>

namespace ultrantor
{
/**
 * @brief Lightweight Seastar-inspired zero-copy reference-counted buffer slice.
 *
 * Allows sharing sub-ranges (via share(pos, len)), trimming front/back in O(1),
 * and attaching custom deleters (e.g., returning memory to a thread-local pool)
 * without copying underlying bytes.
 */
class TemporaryBuffer
{
  public:
    using Deleter = void (*)(void *ctx, char *data, std::size_t cap);

    TemporaryBuffer() noexcept = default;

    explicit TemporaryBuffer(std::size_t size)
        : size_(size), capacity_(size)
    {
        if (size > 0)
        {
            auto *blk = new ControlBlock{};
            blk->data = new char[size];
            blk->capacity = size;
            blk->ctx = nullptr;
            blk->deleter = [](void *, char *d, std::size_t) { delete[] d; };
            ctrl_ = blk;
            data_ = blk->data;
        }
    }

    TemporaryBuffer(char *data,
                    std::size_t size,
                    void *ctx,
                    Deleter deleter) noexcept
        : data_(data), size_(size), capacity_(size)
    {
        if (data_ != nullptr)
        {
            auto *blk = new ControlBlock{};
            blk->data = data;
            blk->capacity = size;
            blk->ctx = ctx;
            blk->deleter = deleter;
            ctrl_ = blk;
        }
    }

    ~TemporaryBuffer()
    {
        release();
    }

    TemporaryBuffer(TemporaryBuffer &&other) noexcept
        : data_(other.data_),
          size_(other.size_),
          capacity_(other.capacity_),
          ctrl_(other.ctrl_)
    {
        other.data_ = nullptr;
        other.size_ = 0;
        other.capacity_ = 0;
        other.ctrl_ = nullptr;
    }

    TemporaryBuffer &operator=(TemporaryBuffer &&other) noexcept
    {
        if (this != &other)
        {
            release();
            data_ = other.data_;
            size_ = other.size_;
            capacity_ = other.capacity_;
            ctrl_ = other.ctrl_;
            other.data_ = nullptr;
            other.size_ = 0;
            other.capacity_ = 0;
            other.ctrl_ = nullptr;
        }
        return *this;
    }

    TemporaryBuffer(const TemporaryBuffer &) = delete;
    TemporaryBuffer &operator=(const TemporaryBuffer &) = delete;

    /**
     * @brief Create a zero-copy shared view of [pos, pos + len).
     */
    TemporaryBuffer share(std::size_t pos, std::size_t len) const
    {
        assert(pos <= size_ && len <= size_ - pos);
        if (len == 0 || ctrl_ == nullptr)
        {
            return TemporaryBuffer{};
        }
        ctrl_->refs.fetch_add(1, std::memory_order_relaxed);
        TemporaryBuffer out;
        out.data_ = data_ + pos;
        out.size_ = len;
        out.capacity_ = capacity_ - pos;
        out.ctrl_ = ctrl_;
        return out;
    }

    TemporaryBuffer share() const
    {
        return share(0, size_);
    }

    void trimFront(std::size_t n) noexcept
    {
        assert(n <= size_);
        data_ += n;
        size_ -= n;
    }

    void trimBack(std::size_t n) noexcept
    {
        assert(n <= size_);
        size_ -= n;
    }

    char *getWrite() noexcept
    {
        return data_;
    }

    const char *get() const noexcept
    {
        return data_;
    }

    std::size_t size() const noexcept
    {
        return size_;
    }

    bool empty() const noexcept
    {
        return size_ == 0;
    }

    std::string_view view() const noexcept
    {
        return std::string_view(data_, size_);
    }

    static TemporaryBuffer copyOf(std::string_view sv)
    {
        TemporaryBuffer buf(sv.size());
        if (!sv.empty())
        {
            std::memcpy(buf.getWrite(), sv.data(), sv.size());
        }
        return buf;
    }

  private:
    struct ControlBlock
    {
        std::atomic<std::size_t> refs{1};
        char *data{nullptr};
        std::size_t capacity{0};
        void *ctx{nullptr};
        Deleter deleter{nullptr};
    };

    void release() noexcept
    {
        if (ctrl_ != nullptr &&
            ctrl_->refs.fetch_sub(1, std::memory_order_acq_rel) == 1)
        {
            if (ctrl_->deleter != nullptr)
            {
                ctrl_->deleter(ctrl_->ctx, ctrl_->data, ctrl_->capacity);
            }
            delete ctrl_;
        }
        data_ = nullptr;
        size_ = 0;
        capacity_ = 0;
        ctrl_ = nullptr;
    }

    char *data_{nullptr};
    std::size_t size_{0};
    std::size_t capacity_{0};
    ControlBlock *ctrl_{nullptr};
};

/**
 * @brief Lock-free thread-local object pool for EventLoop-affine allocations.
 *
 * Eliminates mutex contention on hot paths (HTTP requests, buffers, timers)
 * while bounding retained idle memory to avoid Seastar-style RAM bloat.
 */
template <typename T, std::size_t MaxCached = 128>
class ThreadLocalPool : NonCopyable
{
  public:
    ~ThreadLocalPool()
    {
        for (T *ptr : freeList_)
        {
            delete ptr;
        }
    }

    template <typename... Args>
    T *acquire(Args &&...args)
    {
        if (!freeList_.empty())
        {
            T *ptr = freeList_.back();
            freeList_.pop_back();
            return ptr;
        }
        return new T(std::forward<Args>(args)...);
    }

    void release(T *ptr) noexcept
    {
        if (ptr == nullptr)
            return;
        if (freeList_.size() < MaxCached)
        {
            freeList_.push_back(ptr);
        }
        else
        {
            delete ptr;
        }
    }

    std::size_t cachedCount() const noexcept
    {
        return freeList_.size();
    }

  private:
    std::vector<T *> freeList_;
};

}  // namespace ultrantor
