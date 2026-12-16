#pragma once
// SlabAllocator.h — size-class slab allocator with thread-local free
// lists (seastar-inspired; drogon-web memory discipline).
//
// Design goals:
//
//   * Zero locks and zero atomics on the hot path. All state is
//     thread_local, so allocate/deallocate reduce to a free-list pop
//     or a bump carve plus an intrusive push. No shared state exists,
//     so any thread may allocate or free any block at any time.
//
//   * Power-of-two size classes from 16 B to 64 KiB (13 classes). A
//     request is rounded up with std::bit_ceil and the class index is
//     std::countr_zero(classBytes) - 4, so both lookups are exact and
//     branch-light. Every class size divides kRegionBytes evenly, so
//     bump carving leaves no interior fragmentation between classes.
//
//   * Blocks larger than kMaxPooledBlockSize bypass the pool entirely
//     and go straight to ::operator new[]/delete[]. The caller passes
//     the same size to both calls (the size is what selects the
//     class), so no per-block header word is stored: every byte of a
//     pooled block is usable by its owner.
//
//   * Pooled blocks are carved from 64 KiB bump regions obtained
//     lazily per thread. Regions are never returned to the OS (the
//     seastar shard model): the memory footprint is bounded by each
//     thread's peak block usage. When a region cannot satisfy the
//     next carve, a fresh region is allocated and the old tail is
//     abandoned; the abandoned tail is bounded by kRegionBytes per
//     class transition and is reclaimed by the free lists over time.
//
//   * Freed blocks are threaded into their class free list through
//     their own first 8 bytes (intrusive LIFO). Pooled blocks are at
//     least 16 B, so the 8-byte link always fits inside the block.
//
// Cross-thread behavior: a block freed on a thread other than its
// allocating thread migrates to the freeing thread's class list. This
// is harmless — regions live for the process lifetime, so a migrated
// block can never be reused by a dead region — but it does mean a
// thread that exits abandons its pooled memory. Use a fixed thread
// pool (the EventLoopThreadPool model) for long-lived servers.
//
// Alignment: regions come from ::operator new[] (>= max_align_t,
// 16 B on x86-64) and every class size is a multiple of 16 B, so all
// pooled blocks are 16-byte aligned. Consumers requiring stricter
// alignment (e.g. AVX2 32 B) must allocate such blocks through the
// passthrough path (size > kMaxPooledBlockSize) or via operator new
// directly; this allocator does not over-align.
//
// Exceptions: allocate() throws std::bad_alloc only when the backing
// region allocation fails (the same contract as ::operator new[]).
// deallocate() is noexcept.
//
// Intended consumers (wiring is deliberately separate from this
// header so the production path changes only once profiling evidence
// exists): MsgBuffer storage grow/shrink cycles, connection objects,
// and cross-thread task payloads.
//
// Tested by phase3_tests/phase_ub1_slab_tests.cc.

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
    // Smallest pooled block. Also the effective minimum for any
    // request below it (allocate(0) yields a kMinBlockSize block).
    static constexpr std::size_t kMinBlockSize = 16;
    // Largest pooled block. Requests above this bypass the pool and
    // use ::operator new[]/delete[] directly.
    static constexpr std::size_t kMaxPooledBlockSize = 64 * 1024;
    // Bump region size. Equal to kMaxPooledBlockSize so the largest
    // class carves a region exactly, and every smaller power-of-two
    // class divides it evenly.
    static constexpr std::size_t kRegionBytes = 64 * 1024;

    // Returns a writable block of at least `bytes` bytes, 16-byte
    // aligned. `bytes` must be passed unchanged to deallocate().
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
        // Bump-carve from the thread's current region.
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

    // Returns a block previously obtained from allocate() with a
    // `bytes` value that maps to the same size class. No-op on
    // nullptr. Never throws.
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

    // Classes 2^4 .. 2^16 inclusive.
    static constexpr std::size_t kNumClasses = 13;

    struct Tls
    {
        // Intrusive LIFO heads, one per size class.
        void *freeLists[kNumClasses] = {nullptr};
        char *regionCursor = nullptr;
        char *regionEnd = nullptr;
    };

    static Tls &tls() noexcept
    {
        // Function-local thread_local: one instance per thread per
        // program image, lazily initialized, no dynamic-init order
        // hazards. Across DSO boundaries each image may keep its own
        // lists; that only migrates blocks between lists (harmless,
        // see header comment) and never corrupts.
        static thread_local Tls t;
        return t;
    }

    static std::size_t classSizeOf(std::size_t bytes) noexcept
    {
        // bytes is in [kMinBlockSize, kMaxPooledBlockSize] here.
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
        // classBytes is a power of two in [2^4, 2^16].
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

}  // namespace ultrantor