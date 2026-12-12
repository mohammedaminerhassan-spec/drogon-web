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
    size_t initialBlock{4 * 1024};
    size_t maxBlock{64 * 1024};
    size_t maxRetainedBytes{256 * 1024};
    size_t alignment{alignof(std::max_align_t)};
};

struct ArenaStats
{
    size_t blocksOwned{0};
    size_t bytesReserved{0};
    size_t bytesUsed{0};
    size_t bytesUsedHighWater{0};
    uint64_t allocations{0};
    uint64_t largeAllocations{0};
};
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
    void *allocate(size_t bytes,
                   size_t alignment = alignof(std::max_align_t));
    template <typename T, typename... Args>
    T *allocateObject(Args &&...args)
    {
        static_assert(std::is_object<T>::value,
                      "Arena::allocateObject requires an object type");
        void *storage = allocate(sizeof(T), alignof(T));
        return new (storage) T(std::forward<Args>(args)...);
    }
    template <typename T, typename... Args>
    T *allocateTrackedObject(Args &&...args)
    {
        T *object = allocateObject<T>(std::forward<Args>(args)...);
        registerDestructor(object);
        return object;
    }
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
    std::string_view copyString(std::string_view src);
    std::string_view copyString(const char *data, size_t length);
    std::string_view createString(std::string_view src);
    static std::string materialize(std::string_view src)
    {
        return std::string(src);
    }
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
