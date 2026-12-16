#pragma once
#include <ultrantor/utils/NonCopyable.h>
#include <ultrantor/utils/SlabAllocator.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>
#include <type_traits>
#include <memory>
#include <assert.h>
namespace ultrantor
{
template <typename T>
class MpscQueue : public NonCopyable
{
  public:
    MpscQueue()
        : head_(newNode()), tail_(head_.load(std::memory_order_relaxed))
    {
    }
    ~MpscQueue()
    {
        T output;
        while (this->dequeue(output))
        {
        }
        BufferNode *front = head_.load(std::memory_order_relaxed);
        deleteNode(front);
    }
    void enqueue(T &&input)
    {
        BufferNode *node{newNode(std::move(input))};
        BufferNode *prevhead{head_.exchange(node, std::memory_order_acq_rel)};
        prevhead->next_.store(node, std::memory_order_release);
    }
    void enqueue(const T &input)
    {
        BufferNode *node{newNode(input)};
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
        deleteNode(tail);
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

    // Node storage goes through SlabAllocator (size-class free lists)
    // instead of the global heap: enqueue is the hottest path of the
    // queue, and the slab reduces the steady-state node alloc/free to
    // a thread-local free-list pop/push. Nodes are allocated by
    // producers and reclaimed by the single consumer, so blocks
    // migrate across threads' free lists — harmless by SlabAllocator's
    // design (regions live for the process lifetime; see its header).
    // All atomic operations and their memory orders are unchanged;
    // only node storage/reclaim differs.
    static BufferNode *newNode()
    {
        void *mem = SlabAllocator::allocate(sizeof(BufferNode));
        try
        {
            return new (mem) BufferNode();
        }
        catch (...)
        {
            SlabAllocator::deallocate(mem, sizeof(BufferNode));
            throw;
        }
    }
    template <typename Arg>
    static BufferNode *newNode(Arg &&arg)
    {
        void *mem = SlabAllocator::allocate(sizeof(BufferNode));
        try
        {
            return new (mem) BufferNode(std::forward<Arg>(arg));
        }
        catch (...)
        {
            SlabAllocator::deallocate(mem, sizeof(BufferNode));
            throw;
        }
    }
    // Not noexcept: matches the pre-slab `delete` semantics, which
    // let a throwing ~T propagate (T is std::function in practice).
    static void deleteNode(BufferNode *node)
    {
        if (node == nullptr)
        {
            return;
        }
        node->~BufferNode();
        SlabAllocator::deallocate(node, sizeof(BufferNode));
    }

    alignas(64) std::atomic<BufferNode *> head_;
    alignas(64) std::atomic<BufferNode *> tail_;
};
template <typename T>
class BoundedMpmcQueue : public NonCopyable
{
  public:
    explicit BoundedMpmcQueue(std::size_t capacity = 1024)
        : capacity_(roundUpToPowerOfTwo(capacity)), mask_(capacity_ - 1)
    {
        cells_.reset(new Cell[capacity_]);
        for (std::size_t i = 0; i < capacity_; ++i)
        {
            cells_[i].sequence.store(i, std::memory_order_relaxed);
        }
    }
    bool tryEnqueue(T &&input, std::uint64_t *ticketOut = nullptr)
    {
        const std::uint64_t ticket =
            ticketCounter_.fetch_add(1, std::memory_order_relaxed);
        if (ticketOut != nullptr)
            *ticketOut = ticket;
        Cell *cell = nullptr;
        std::size_t position = enqueuePos_.load(std::memory_order_relaxed);
        for (;;)
        {
            cell = &cells_[position & mask_];
            const std::size_t sequence =
                cell->sequence.load(std::memory_order_acquire);
            const std::ptrdiff_t difference =
                static_cast<std::ptrdiff_t>(sequence - position);
            if (difference == 0)
            {
                if (enqueuePos_.compare_exchange_weak(position,
                                                      position + 1,
                                                      std::memory_order_relaxed,
                                                      std::memory_order_relaxed))
                {
                    cell->value = std::move(input);
                    cell->ticket = ticket;
                    cell->sequence.store(position + 1,
                                         std::memory_order_release);
                    return true;
                }
            }
            else if (difference < 0)
            {
                return false;
            }
            else
            {
                position = enqueuePos_.load(std::memory_order_relaxed);
            }
        }
    }
    bool tryEnqueue(const T &input, std::uint64_t *ticketOut = nullptr)
    {
        const std::uint64_t ticket =
            ticketCounter_.fetch_add(1, std::memory_order_relaxed);
        if (ticketOut != nullptr)
            *ticketOut = ticket;
        Cell *cell = nullptr;
        std::size_t position = enqueuePos_.load(std::memory_order_relaxed);
        for (;;)
        {
            cell = &cells_[position & mask_];
            const std::size_t sequence =
                cell->sequence.load(std::memory_order_acquire);
            const std::ptrdiff_t difference =
                static_cast<std::ptrdiff_t>(sequence - position);
            if (difference == 0)
            {
                if (enqueuePos_.compare_exchange_weak(position,
                                                      position + 1,
                                                      std::memory_order_relaxed,
                                                      std::memory_order_relaxed))
                {
                    cell->value = input;
                    cell->ticket = ticket;
                    cell->sequence.store(position + 1,
                                         std::memory_order_release);
                    return true;
                }
            }
            else if (difference < 0)
            {
                return false;
            }
            else
            {
                position = enqueuePos_.load(std::memory_order_relaxed);
            }
        }
    }
    bool tryDequeue(T &output)
    {
        Cell *cell = nullptr;
        std::size_t position = dequeuePos_.load(std::memory_order_relaxed);
        for (;;)
        {
            cell = &cells_[position & mask_];
            const std::size_t sequence =
                cell->sequence.load(std::memory_order_acquire);
            const std::ptrdiff_t difference =
                static_cast<std::ptrdiff_t>(sequence - (position + 1));
            if (difference == 0)
            {
                if (dequeuePos_.compare_exchange_weak(position,
                                                      position + 1,
                                                      std::memory_order_relaxed,
                                                      std::memory_order_relaxed))
                {
                    break;
                }
            }
            else if (difference < 0)
            {
                return false;
            }
            else
            {
                position = dequeuePos_.load(std::memory_order_relaxed);
            }
        }
        output = std::move(cell->value);
        cell->value = T();
        cell->sequence.store(position + capacity_, std::memory_order_release);
        return true;
    }
    bool peekHeadTicket(std::uint64_t &ticket) const
    {
        const std::size_t position =
            dequeuePos_.load(std::memory_order_relaxed);
        const Cell *cell = &cells_[position & mask_];
        if (cell->sequence.load(std::memory_order_acquire) != position + 1)
            return false;
        ticket = cell->ticket;
        return true;
    }
    std::size_t capacity() const
    {
        return capacity_;
    }
    std::size_t sizeApprox() const
    {
        const std::size_t enqueued =
            enqueuePos_.load(std::memory_order_relaxed);
        const std::size_t dequeued =
            dequeuePos_.load(std::memory_order_relaxed);
        const std::size_t difference = enqueued - dequeued;
        return difference > capacity_ ? capacity_ : difference;
    }

  private:
    struct alignas(64) Cell
    {
        std::atomic<std::size_t> sequence;
        T value;
        std::uint64_t ticket{0};
    };
    static std::size_t roundUpToPowerOfTwo(std::size_t capacity)
    {
        std::size_t result = 2;
        while (result < capacity)
            result <<= 1;
        return result;
    }
    std::size_t capacity_;
    std::size_t mask_;
    std::unique_ptr<Cell[]> cells_;
    alignas(64) std::atomic<std::size_t> enqueuePos_{0};
    std::atomic<std::uint64_t> ticketCounter_{0};
    alignas(64) std::atomic<std::size_t> dequeuePos_{0};
};

}
