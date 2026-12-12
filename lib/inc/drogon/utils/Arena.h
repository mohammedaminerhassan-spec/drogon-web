#pragma once

#include <drogon/exports.h>

#include <cstddef>
#include <cstdint>
#include <new>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace drogon
{
namespace utils
{

struct ArenaOptions
{
    /// Payload size of the first block created by a fresh arena.
    size_t initialBlock{4 * 1024};
    /// Largest bump block. Single allocations that do not fit in a
    /// maxBlock-sized block (including worst-case alignment padding)
    /// take the large-allocation malloc passthrough instead.
    size_t maxBlock{64 * 1024};
    /// Retention ceiling applied by reset(): owned blocks are kept for
    /// reuse (newest first) until their combined payload capacity would
    /// exceed this many bytes; the excess is freed back to the OS.
    /// The ceiling bounds the worst case only - retained bytes track the
    /// historical peak of this instance, so an arena that only ever saw
    /// small requests retains only a few blocks. 0 retains nothing.
    size_t maxRetainedBytes{256 * 1024};
    /// Base alignment of every block payload (power of two). Allocations
    /// requesting a larger alignment are still honored through in-block
    /// padding computed from the real address.
    size_t alignment{alignof(std::max_align_t)};
};

struct ArenaStats
{
    /// Blocks currently owned (active + retained after reset()).
    size_t blocksOwned{0};
    /// Sum of payload capacities of owned blocks. Large passthrough
    /// allocations are not counted here; see bytesUsed.
    size_t bytesReserved{0};
    /// Bytes handed out in the current cycle: bump allocations including
    /// alignment padding, plus outstanding large allocations.
    size_t bytesUsed{0};
    /// Lifetime peak of bytesUsed. Not lowered by reset().
    size_t bytesUsedHighWater{0};
    /// Cumulative allocation count since construction (reset() does not
    /// lower it). Counts every allocate() call that returned storage,
    /// including zero-size requests.
    uint64_t allocations{0};
    /// Cumulative count of large passthrough allocations.
    uint64_t largeAllocations{0};
};

/// Request-scoped bump arena allocator over chained, pooled blocks.
///
/// Intended lifetime: one arena per request (or per parse/render
/// staging area on a single EventLoop thread), allocated from freely
/// during the request and reset() at the request boundary.
/// Individual frees do
/// not exist; reset() rewinds every block at once, runs the destructors
/// of explicitly tracked objects in reverse registration order, frees
/// large passthrough allocations, and returns blocks to the free list
/// (retained up to ArenaOptions::maxRetainedBytes, excess freed).
///
/// Growth: block sizes double from initialBlock up to maxBlock
/// (4 KiB, 8 KiB, ... 64 KiB, 64 KiB, ... by default), but a block is
/// never created smaller than the allocation that triggered it (while
/// still capped at maxBlock; larger requests go to the passthrough).
/// Doubling bounds the number of distinct block sizes at O(log) and
/// keeps internal waste below one block; the 64 KiB cap keeps block
/// reuse granularity fine and avoids large mmap churn per request.
///
/// Pointers and string_views handed out stay valid across further
/// allocations (blocks never move) and are invalidated only by
/// reset(), move assignment over this arena, or destruction.
///
/// Threading: NOT thread-safe by design. One thread owns an instance
/// at a time (the drogon use case is the EventLoop thread that owns
/// the connection parser / request). All counters are plain integers.
/// If cross-thread sharing is ever required, wrap a single Arena in a
/// small mutex guard (Round-1 intentionally ships no such wrapper):
///
///   struct SynchronizedArena {
///       drogon::utils::Arena arena;
///       std::mutex mutex;
///       void *allocate(size_t n, size_t a = alignof(std::max_align_t))
///       {
///           std::lock_guard<std::mutex> lock(mutex);
///           return arena.allocate(n, a);
///       }
///   };
///
/// Memory contents: reset() does NOT scrub payload bytes. Reused
/// blocks hand back whatever previous cycles left behind, exactly
/// like malloc reuse. Do not place secrets whose remanence matters
/// in an arena that outlives the trust boundary (see the scrubbing
/// RAII pattern in PasswordHash.cc for that separate concern).
///
/// Failure handling: allocate() throws std::bad_alloc on size
/// overflow or allocation failure and std::invalid_argument on a
/// non-power-of-two alignment. A failed allocate() leaves the arena
/// unchanged (no partial bump).
class DROGON_EXPORT Arena
{
  public:
    explicit Arena(const ArenaOptions &options = ArenaOptions{});
    ~Arena();

    Arena(const Arena &) = delete;
    Arena &operator=(const Arena &) = delete;
    Arena(Arena &&other);
    Arena &operator=(Arena &&other);

    void swap(Arena &other) noexcept;

    /// Bump-allocate bytes storage aligned to alignment (power of
    /// two). Zero-size requests return a valid aligned pointer and
    /// consume one byte so the result is always dereferenceable as
    /// storage of size 1. Storage larger than fits a maxBlock block
    /// is served by an aligned operator-new passthrough tracked
    /// separately and freed by reset().
    void *allocate(size_t bytes,
                   size_t alignment = alignof(std::max_align_t));

    /// Placement-new convenience. Round-1 zone semantics: the arena
    /// does NOT register a destructor for the returned object; its
    /// destructor runs only if tracked (registerDestructor or
    /// allocateTrackedObject). Untracked objects must be trivially
    /// destructible (or leak-by-design until reset, with any heap
    /// resources they own released by their owner before reset()).
    /// If the constructor throws, the exception propagates and the
    /// storage slot stays consumed until reset().
    template <typename T, typename... Args>
    T *allocateObject(Args &&...args)
    {
        static_assert(std::is_object<T>::value,
                      "Arena::allocateObject requires an object type");
        void *storage = allocate(sizeof(T), alignof(T));
        return new (storage) T(std::forward<Args>(args)...);
    }

    /// allocateObject() plus destructor registration: the object
    /// destructor runs at reset() (and at destruction) in reverse
    /// registration order relative to all other tracked objects.
    /// Registration may throw std::bad_alloc (registry growth); on
    /// failure the constructed object stays valid until reset() but
    /// its destructor will not run.
    template <typename T, typename... Args>
    T *allocateTrackedObject(Args &&...args)
    {
        T *object = allocateObject<T>(std::forward<Args>(args)...);
        registerDestructor(object);
        return object;
    }

    /// Register an already-constructed object for destruction at
    /// reset(). nullptr is ignored. Registering the same pointer
    /// twice destroys it twice - that is a caller bug. Throws
    /// std::bad_alloc if the registry must grow and allocation fails.
    template <typename T>
    void registerDestructor(T *ptr)
    {
        static_assert(std::is_object<T>::value,
                      "Arena::registerDestructor requires an object type");
        static_assert(!std::is_const<T>::value,
                      "Arena::registerDestructor requires mutable T");
        if (ptr == nullptr)
        {
            return;
        }
        TrackedDtor entry;
        entry.ptr = static_cast<void *>(ptr);
        entry.destroy = [](void *p) { static_cast<T *>(p)->~T(); };
        tracked_.push_back(entry);
    }

    /// Copy src into the arena and return a view of the copy. The
    /// copy is NUL-terminated (one extra byte, not counted in the
    /// view size) so view.data() is usable as a C string; embedded
    /// NUL bytes in src are preserved and the view size remains
    /// authoritative. data must be valid when length > 0.
    std::string_view copyString(std::string_view src);
    std::string_view copyString(const char *data, size_t length);

    /// Alias of copyString(std::string_view): arena-resident string
    /// creation. Prefer the copyString spelling at new call sites.
    std::string_view createString(std::string_view src);

    /// Escape hatch: materialize an arena-backed view into an owning
    /// std::string that survives reset(). This copies; views that
    /// must outlive the cycle have no cheaper correct option.
    static std::string materialize(std::string_view src)
    {
        return std::string(src);
    }

    /// End-of-cycle reset: run tracked destructors in reverse
    /// registration order, free large passthrough allocations, free
    /// retained blocks beyond maxRetainedBytes, and rewind every
    /// remaining block for LIFO reuse. noexcept: exceptions escaping
    /// a tracked destructor are caught and discarded so the remaining
    /// destructors still run and teardown completes; tracked types
    /// should still keep destructors noexcept by default (they
    /// normally are). Payload bytes are not scrubbed (see class docs).
    /// Registering new destructors from inside a tracked destructor
    /// while reset() runs is unsupported: such registrations are
    /// discarded by the reset in progress and their destructors do
    /// not run.
    void reset() noexcept;

    ArenaStats stats() const noexcept
    {
        return ArenaStats{blockCount_,
                          bytesReserved_,
                          bytesUsed_,
                          bytesUsedHighWater_,
                          allocations_,
                          largeAllocations_};
    }

    const ArenaOptions &options() const noexcept
    {
        return options_;
    }

  private:
    struct Block
    {
        char *payload{nullptr};
        size_t capacity{0};
        size_t used{0};
        size_t alignment{0};
        void *allocation{nullptr};
        size_t allocationSize{0};
        Block *next{nullptr};
    };

    struct LargeAllocation
    {
        void *ptr{nullptr};
        size_t bytes{0};
        size_t alignment{0};
        LargeAllocation *next{nullptr};
    };

    struct TrackedDtor
    {
        using Function = void (*)(void *);
        void *ptr{nullptr};
        Function destroy{nullptr};
    };

    static Block *createBlock(size_t payloadCapacity,
                              size_t blockAlignment);
    static void destroyBlock(Block *block) noexcept;
    void *allocateLarge(size_t bytes, size_t alignment);
    void runTrackedDestructors() noexcept;
    void freeLargeAllocations() noexcept;
    void pruneRetainedBlocks() noexcept;
    void releaseAllBlocks() noexcept;
    void teardown() noexcept;
    void recordAllocation(size_t usedExtra) noexcept;

    ArenaOptions options_;
    size_t blockAlignment_{0};
    size_t nextBlockSize_{0};
    Block *head_{nullptr};
    Block *current_{nullptr};
    LargeAllocation *largeHead_{nullptr};
    std::vector<TrackedDtor> tracked_;
    size_t blockCount_{0};
    size_t bytesReserved_{0};
    size_t bytesUsed_{0};
    size_t bytesUsedHighWater_{0};
    uint64_t allocations_{0};
    uint64_t largeAllocations_{0};
};

inline void swap(Arena &one, Arena &two) noexcept
{
    one.swap(two);
}

}
}
