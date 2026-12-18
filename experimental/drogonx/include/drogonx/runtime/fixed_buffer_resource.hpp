#pragma once

#include <cstddef>
#include <memory>
#include <memory_resource>
#include <new>
#include <span>

namespace drogonx::runtime
{

class FixedBufferResource final : public std::pmr::memory_resource
{
  public:
    explicit FixedBufferResource(std::span<std::byte> storage) noexcept
        : storage_(storage)
    {
    }

    FixedBufferResource(const FixedBufferResource &) = delete;
    FixedBufferResource &operator=(const FixedBufferResource &) = delete;

    [[nodiscard]] std::size_t capacity() const noexcept
    {
        return storage_.size();
    }

    [[nodiscard]] std::size_t used_bytes() const noexcept
    {
        return offset_;
    }

    [[nodiscard]] std::size_t remaining_bytes() const noexcept
    {
        return storage_.size() - offset_;
    }

    void reset() noexcept
    {
        offset_ = 0;
    }

  private:
    void *do_allocate(std::size_t bytes, std::size_t alignment) override
    {
        if (offset_ > storage_.size() || storage_.data() == nullptr)
            throw std::bad_alloc();

        const std::size_t requested = bytes == 0 ? 1 : bytes;
        void *candidate = storage_.data() + offset_;
        std::size_t space = storage_.size() - offset_;
        void *aligned = std::align(alignment, requested, candidate, space);
        if (aligned == nullptr)
            throw std::bad_alloc();

        const auto *base = storage_.data();
        const auto *result = static_cast<const std::byte *>(aligned);
        const std::size_t start = static_cast<std::size_t>(result - base);
        if (start > storage_.size() || requested > storage_.size() - start)
            throw std::bad_alloc();

        offset_ = start + requested;
        return aligned;
    }

    void do_deallocate(void *, std::size_t, std::size_t) override
    {
    }

    [[nodiscard]] bool do_is_equal(
        const std::pmr::memory_resource &other) const noexcept override
    {
        return this == &other;
    }

    std::span<std::byte> storage_;
    std::size_t offset_{0};
};

}
