#pragma once

#include <ultrantor/utils/NonCopyable.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <memory_resource>
#include <new>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <vector>

#if defined(__linux__)
#include <cerrno>
#include <linux/mempolicy.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace ultrantor
{

enum class NumaBindingStatus
{
    not_requested,
    bound,
    best_effort_fallback
};

enum class NumaBindPolicy
{
    best_effort,
    require_bound
};

#if defined(__linux__)
// Single bump-pointer arena over one mmap'd region (optionally bound to a
// NUMA node). Thread-safety: do_allocate() is safe for concurrent use -
// the bump offset is advanced with a CAS loop, so each caller reserves a
// distinct region; do_deallocate() is a no-op per the pmr contract.
// Memory is reclaimed only by reset() or destruction. Linux only.
class NumaArena final : public std::pmr::memory_resource
{
  public:
    explicit NumaArena(std::size_t capacity,
                       std::optional<std::uint32_t> node = std::nullopt,
                       NumaBindPolicy policy = NumaBindPolicy::best_effort)
        : capacity_(capacity)
    {
        if (capacity_ == 0)
        {
            throw std::invalid_argument("NumaArena capacity must be non-zero");
        }
        void *mapping = ::mmap(nullptr,
                               capacity_,
                               PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS,
                               -1,
                               0);
        if (mapping == MAP_FAILED)
        {
            throw std::system_error(
                errno, std::generic_category(), "mmap NumaArena");
        }
        data_ = static_cast<std::byte *>(mapping);

#if defined(MADV_HUGEPAGE)
        (void)::madvise(data_, capacity_, MADV_HUGEPAGE);
#endif

        if (!node)
        {
            return;
        }
        constexpr std::size_t bits = sizeof(unsigned long) * 8U;
        const std::size_t word = static_cast<std::size_t>(*node) / bits;
        std::vector<unsigned long> mask(word + 1, 0UL);
        mask[word] |= 1UL << (static_cast<std::size_t>(*node) % bits);
#ifdef SYS_mbind
        const unsigned long maxnode = static_cast<unsigned long>(*node) + 1UL;
        const long rc = ::syscall(SYS_mbind,
                                  data_,
                                  capacity_,
                                  MPOL_BIND,
                                  mask.data(),
                                  maxnode,
                                  0UL);
        if (rc == 0)
        {
            bindingStatus_ = NumaBindingStatus::bound;
            return;
        }
        bindingError_ = errno;
#else
        bindingError_ = ENOSYS;
#endif
        if (policy == NumaBindPolicy::require_bound)
        {
            const int error = bindingError_;
            ::munmap(data_, capacity_);
            data_ = nullptr;
            throw std::system_error(
                error, std::generic_category(), "mbind NumaArena");
        }
        bindingStatus_ = NumaBindingStatus::best_effort_fallback;
    }

    ~NumaArena() override
    {
        if (data_ != nullptr)
        {
            ::munmap(data_, capacity_);
        }
    }

    NumaArena(const NumaArena &) = delete;
    NumaArena &operator=(const NumaArena &) = delete;

    std::size_t capacity() const noexcept
    {
        return capacity_;
    }

    std::size_t usedBytes() const noexcept
    {
        return offset_.load(std::memory_order_relaxed);
    }

    std::size_t remainingBytes() const noexcept
    {
        return capacity_ - offset_.load(std::memory_order_relaxed);
    }

    NumaBindingStatus bindingStatus() const noexcept
    {
        return bindingStatus_;
    }

    int bindingError() const noexcept
    {
        return bindingError_;
    }

    void reset() noexcept
    {
        offset_.store(0, std::memory_order_relaxed);
    }

  private:
    void *do_allocate(std::size_t bytes, std::size_t alignment) override
    {
        if (data_ == nullptr)
        {
            throw std::bad_alloc();
        }
        const std::size_t requested = bytes == 0 ? 1 : bytes;
        for (;;)
        {
            // Non-const: compare_exchange_weak updates it with the winning
            // value on contention.
            std::size_t offset = offset_.load(std::memory_order_relaxed);
            if (offset > capacity_)
            {
                throw std::bad_alloc();
            }
            void *candidate = data_ + offset;
            std::size_t space = capacity_ - offset;
            void *aligned = std::align(alignment, requested, candidate, space);
            if (aligned == nullptr)
            {
                throw std::bad_alloc();
            }
            const auto *base = data_;
            const auto *result = static_cast<const std::byte *>(aligned);
            const std::size_t start = static_cast<std::size_t>(result - base);
            if (start > capacity_ || requested > capacity_ - start)
            {
                throw std::bad_alloc();
            }
            const std::size_t newOffset = start + requested;
            // Reserve [start, newOffset) atomically. On contention
            // compare_exchange_weak refreshes `offset` with the winning
            // value and the loop retries from the updated cursor.
            if (offset_.compare_exchange_weak(offset,
                                              newOffset,
                                              std::memory_order_acq_rel,
                                              std::memory_order_relaxed))
            {
                return aligned;
            }
        }
    }

    void do_deallocate(void *, std::size_t, std::size_t) override
    {
    }

    bool do_is_equal(const std::pmr::memory_resource &other) const noexcept override
    {
        return this == &other;
    }

    std::byte *data_{nullptr};
    std::size_t capacity_{0};
    std::atomic<std::size_t> offset_{0};
    NumaBindingStatus bindingStatus_{NumaBindingStatus::not_requested};
    int bindingError_{0};
};
#endif

}
