#pragma once

#if defined(__has_include) && __has_include(<bit>) && \
    (__cplusplus >= 202002L || (defined(_MSVC_LANG) && _MSVC_LANG >= 202002L))
#include <bit>
#define ULTRANTOR_SLAB_HAS_BIT 1
#endif
#include <cstddef>
#include <new>

namespace ultrantor
{

class SlabAllocator final
{
  public:
    static constexpr std::size_t kMinBlockSize = 16;
    static constexpr std::size_t kMaxPooledBlockSize = 64 * 1024;
    static constexpr std::size_t kRegionBytes = 64 * 1024;

    static void *allocate(std::size_t bytes)
    {
        if (bytes > kMaxPooledBlockSize)
        {
            return ::operator new[](bytes != 0 ? bytes : 1);
        }
        const std::size_t classBytes =
            bytes < kMinBlockSize ? kMinBlockSize : classSizeOf(bytes);
        Tls &t = tls();
        void *&head = t.freeLists[classIndexOf(classBytes)];
        if (head != nullptr)
        {
            void *const block = head;
            head = *static_cast<void **>(block);
            return block;
        }
        const std::size_t remaining =
            static_cast<std::size_t>(t.regionEnd - t.regionCursor);
        if (remaining < classBytes)
        {
            char *const region = new char[kRegionBytes];
            t.regionCursor = region;
            t.regionEnd = region + kRegionBytes;
        }
        void *const block = t.regionCursor;
        t.regionCursor += classBytes;
        return block;
    }

    // CONTRACT: `bytes` MUST be the exact size originally passed to
    // allocate() for this block, and the block must never be freed with
    // operator delete. The size class is recomputed from `bytes` (it is
    // not stored in the block); a mismatch would push the block onto the
    // wrong free list and later hand out an undersized block. Regions are
    // per-thread 64 KiB chunks that are never returned to the OS, so a
    // block freed from a different thread than it was allocated on is
    // safely recycled through the freeing thread's free lists.
    static void deallocate(void *ptr, std::size_t bytes) noexcept
    {
        if (ptr == nullptr)
        {
            return;
        }
        if (bytes > kMaxPooledBlockSize)
        {
            ::operator delete[](ptr);
            return;
        }
        const std::size_t classBytes =
            bytes < kMinBlockSize ? kMinBlockSize : classSizeOf(bytes);
        Tls &t = tls();
        void *&head = t.freeLists[classIndexOf(classBytes)];
        *static_cast<void **>(ptr) = head;
        head = ptr;
    }

  private:
    SlabAllocator() = delete;

    static constexpr std::size_t kNumClasses = 13;

    struct Tls
    {
        void *freeLists[kNumClasses] = {nullptr};
        char *regionCursor = nullptr;
        char *regionEnd = nullptr;
    };

    static Tls &tls() noexcept
    {
        static thread_local Tls t;
        return t;
    }

    static std::size_t classSizeOf(std::size_t bytes) noexcept
    {
#ifdef ULTRANTOR_SLAB_HAS_BIT
        return std::bit_ceil<std::size_t>(bytes);
#else
        std::size_t v = bytes - 1;
        v |= v >> 1;
        v |= v >> 2;
        v |= v >> 4;
        v |= v >> 8;
        v |= v >> 16;
        return v + 1;
#endif
    }

    static std::size_t classIndexOf(std::size_t classBytes) noexcept
    {
#ifdef ULTRANTOR_SLAB_HAS_BIT
        return std::countr_zero(classBytes) - 4;
#else
        std::size_t idx = 0;
        std::size_t v = classBytes >> 4;
        while ((v & 1u) == 0u)
        {
            v >>= 1;
            ++idx;
        }
        return idx;
#endif
    }
};

}