#pragma once
#include <trantor/utils/NonCopyable.h>
#include <atomic>
#include <cstddef>
#include <type_traits>
#include <memory>
#include <assert.h>
namespace trantor
{
template <typename T>
class MpscQueue : public NonCopyable
{
  public:
    MpscQueue()
        : head_(new BufferNode), tail_(head_.load(std::memory_order_relaxed))
    {
    }
    ~MpscQueue()
    {
        T output;
        while (this->dequeue(output))
        {
        }
        BufferNode *front = head_.load(std::memory_order_relaxed);
        delete front;
    }
    void enqueue(T &&input)
    {
        BufferNode *node{new BufferNode(std::move(input))};
        BufferNode *prevhead{head_.exchange(node, std::memory_order_acq_rel)};
        prevhead->next_.store(node, std::memory_order_release);
    }
    void enqueue(const T &input)
    {
        BufferNode *node{new BufferNode(input)};
        BufferNode *prevhead{head_.exchange(node, std::memory_order_acq_rel)};
        prevhead->next_.store(node, std::memory_order_release);
    }
    bool dequeue(T &output)
    {
        BufferNode *tail = tail_.load(std::memory_order_relaxed);
        BufferNode *next = tail->next_.load(std::memory_order_acquire);

        if (next == nullptr)
        {
            return false;
        }
        output = std::move(next->data_);
        tail_.store(next, std::memory_order_release);
        delete tail;
        return true;
    }

    bool empty()
    {
        BufferNode *tail = tail_.load(std::memory_order_relaxed);
        BufferNode *next = tail->next_.load(std::memory_order_acquire);
        return next == nullptr;
    }

  private:
    struct BufferNode
    {
        BufferNode() = default;
        explicit BufferNode(const T &data) : data_(data)
        {
        }
        explicit BufferNode(T &&data) : data_(std::move(data))
        {
        }
        T data_;
        std::atomic<BufferNode *> next_{nullptr};
    };
    alignas(64) std::atomic<BufferNode *> head_;
    alignas(64) std::atomic<BufferNode *> tail_;
};
template <typename T, std::size_t Capacity = 1024>
class SpscQueue : public NonCopyable
{
    static_assert(Capacity >= 2 && (Capacity & (Capacity - 1)) == 0,
                  "SpscQueue capacity must be a power of two >= 2");

  public:
    SpscQueue() = default;
    static constexpr std::size_t capacity()
    {
        return Capacity;
    }
    bool tryEnqueue(const T &input)
    {
        const std::size_t head = head_.load(std::memory_order_relaxed);
        const std::size_t next = head + 1;
        if (next - tail_.load(std::memory_order_acquire) > Capacity)
            return false;
        buffer_[head & kMask] = input;
        head_.store(next, std::memory_order_release);
        return true;
    }
    bool tryEnqueue(T &&input)
    {
        const std::size_t head = head_.load(std::memory_order_relaxed);
        const std::size_t next = head + 1;
        if (next - tail_.load(std::memory_order_acquire) > Capacity)
            return false;
        buffer_[head & kMask] = std::move(input);
        head_.store(next, std::memory_order_release);
        return true;
    }
    bool tryDequeue(T &output)
    {
        const std::size_t tail = tail_.load(std::memory_order_relaxed);
        if (tail == head_.load(std::memory_order_acquire))
            return false;
        output = std::move(buffer_[tail & kMask]);
        tail_.store(tail + 1, std::memory_order_release);
        return true;
    }
    bool empty() const
    {
        return tail_.load(std::memory_order_acquire) ==
               head_.load(std::memory_order_acquire);
    }
    bool full() const
    {
        return head_.load(std::memory_order_relaxed) + 1 -
                   tail_.load(std::memory_order_acquire) >
               Capacity;
    }

  private:
    static constexpr std::size_t kMask = Capacity - 1;
    T buffer_[Capacity];
    alignas(64) std::atomic<std::size_t> head_{0};
    alignas(64) std::atomic<std::size_t> tail_{0};
    char tailPadding_[64];
};

}
