#pragma once
#include <ultrantor/utils/NonCopyable.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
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
// Bounded lock-free MPMC queue based on per-slot sequence numbers
// (Vyukov scheme). Capacity is fixed at construction (rounded up to a
// power of two) and the ring storage is allocated exactly once, so
// steady-state enqueue/dequeue never allocates. tryEnqueue returns
// false when every cell is claimed but not yet consumed; callers must
// apply explicit overflow handling (EventLoop spills to a deque).
// Every tryEnqueue call consumes one ticket from an internal counter
// (returned through ticketOut even on failure) and stores it in the
// claimed cell, so a consumer can merge this ring with an overflow
// deque by ticket order and preserve per-producer FIFO.
// T must be default-constructible and move-assignable; after a
// successful dequeue the cell value is reset to a default T.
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
    // Ticket of the oldest ready cell, for merging this ring with an
    // overflow deque by ticket order. Single-consumer use only: the
    // caller must be the only thread calling tryDequeue (EventLoop
    // guarantees this), otherwise the peeked cell may be claimed by
    // another consumer before the caller acts on the ticket.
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
    // Approximate under concurrency; telemetry only, never for
    // correctness decisions (a false "empty" is possible while a
    // producer has claimed but not yet published a cell).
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
    // One cell per cache line: producers claim neighbouring cells
    // while the consumer frees them, so an unpadded cell stride
    // (~48B for Func) makes adjacent cells ping-pong between cores.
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
    // ticketCounter_ intentionally shares the enqueuePos_ cache
    // line: producers already bounce that line with the claim CAS.
    alignas(64) std::atomic<std::size_t> enqueuePos_{0};
    std::atomic<std::uint64_t> ticketCounter_{0};
    alignas(64) std::atomic<std::size_t> dequeuePos_{0};
};

}
