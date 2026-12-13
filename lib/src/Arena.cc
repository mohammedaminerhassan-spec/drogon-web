#include <drogon/utils/Arena.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>
#include <stdexcept>
#include <utility>

#if defined(__linux__)
#include <sys/mman.h>
#endif

namespace drogon
{
namespace utils
{
namespace
{

bool isPowerOfTwo(size_t value) noexcept
{
    return value != 0 && (value & (value - 1)) == 0;
}
size_t paddingFor(const void *ptr, size_t alignment) noexcept
{
    const auto address = reinterpret_cast<std::uintptr_t>(ptr);
    const size_t remainder = static_cast<size_t>(address % alignment);
    return remainder == 0 ? 0 : alignment - remainder;
}

size_t checkedAlignUp(size_t value, size_t alignment)
{
    const size_t remainder = value % alignment;
    if (remainder == 0)
    {
        return value;
    }
    const size_t padding = alignment - remainder;
    if (value > (std::numeric_limits<size_t>::max)() - padding)
    {
        throw std::bad_alloc();
    }
    return value + padding;
}

void validateOptions(const ArenaOptions &options)
{
    if (!isPowerOfTwo(options.alignment))
    {
        throw std::invalid_argument(
            "ArenaOptions.alignment must be a power of two");
    }
    if (options.initialBlock == 0)
    {
        throw std::invalid_argument(
            "ArenaOptions.initialBlock must be greater than zero");
    }
    if (options.maxBlock == 0)
    {
        throw std::invalid_argument(
            "ArenaOptions.maxBlock must be greater than zero");
    }
    if (options.maxBlock < options.initialBlock)
    {
        throw std::invalid_argument(
            "ArenaOptions.maxBlock must be at least initialBlock");
    }
}

size_t normalizeBlockAlignment(size_t alignment) noexcept
{
    const size_t minimum = alignof(std::max_align_t);
    return alignment < minimum ? minimum : alignment;
}

}

Arena::Arena(const ArenaOptions &options) : options_(options)
{
    validateOptions(options_);
    blockAlignment_ = normalizeBlockAlignment(options_.alignment);
    nextBlockSize_ = options_.initialBlock;
}

Arena::~Arena()
{
    teardown();
}

Arena::Arena(Arena &&other)
    : options_(other.options_),
      blockAlignment_(other.blockAlignment_),
      nextBlockSize_(other.nextBlockSize_),
      head_(other.head_),
      current_(other.current_),
      largeHead_(other.largeHead_),
      tracked_(std::move(other.tracked_)),
      blockCount_(other.blockCount_),
      bytesReserved_(other.bytesReserved_),
      bytesUsed_(other.bytesUsed_),
      bytesUsedHighWater_(other.bytesUsedHighWater_),
      allocations_(other.allocations_),
      largeAllocations_(other.largeAllocations_)
{
    other.head_ = nullptr;
    other.current_ = nullptr;
    other.largeHead_ = nullptr;
    other.tracked_.clear();
    other.blockCount_ = 0;
    other.bytesReserved_ = 0;
    other.bytesUsed_ = 0;
    other.bytesUsedHighWater_ = 0;
    other.allocations_ = 0;
    other.largeAllocations_ = 0;
    other.nextBlockSize_ = other.options_.initialBlock;
}

Arena &Arena::operator=(Arena &&other)
{
    if (this != &other)
    {
        teardown();
        options_ = other.options_;
        blockAlignment_ = other.blockAlignment_;
        nextBlockSize_ = other.nextBlockSize_;
        head_ = other.head_;
        current_ = other.current_;
        largeHead_ = other.largeHead_;
        tracked_ = std::move(other.tracked_);
        blockCount_ = other.blockCount_;
        bytesReserved_ = other.bytesReserved_;
        bytesUsed_ = other.bytesUsed_;
        bytesUsedHighWater_ = other.bytesUsedHighWater_;
        allocations_ = other.allocations_;
        largeAllocations_ = other.largeAllocations_;
        other.head_ = nullptr;
        other.current_ = nullptr;
        other.largeHead_ = nullptr;
        other.tracked_.clear();
        other.blockCount_ = 0;
        other.bytesReserved_ = 0;
        other.bytesUsed_ = 0;
        other.bytesUsedHighWater_ = 0;
        other.allocations_ = 0;
        other.largeAllocations_ = 0;
        other.nextBlockSize_ = other.options_.initialBlock;
    }
    return *this;
}

void Arena::swap(Arena &other) noexcept
{
    using std::swap;
    swap(options_, other.options_);
    swap(blockAlignment_, other.blockAlignment_);
    swap(nextBlockSize_, other.nextBlockSize_);
    swap(head_, other.head_);
    swap(current_, other.current_);
    swap(largeHead_, other.largeHead_);
    swap(tracked_, other.tracked_);
    swap(blockCount_, other.blockCount_);
    swap(bytesReserved_, other.bytesReserved_);
    swap(bytesUsed_, other.bytesUsed_);
    swap(bytesUsedHighWater_, other.bytesUsedHighWater_);
    swap(allocations_, other.allocations_);
    swap(largeAllocations_, other.largeAllocations_);
}

Arena::Block *Arena::createBlock(size_t payloadCapacity,
                                 size_t blockAlignment)
{
    const size_t headerBytes =
        checkedAlignUp(sizeof(Block), blockAlignment);
    if (payloadCapacity >
        (std::numeric_limits<size_t>::max)() - headerBytes)
    {
        throw std::bad_alloc();
    }
    const size_t total = headerBytes + payloadCapacity;
    void *raw = ::operator new(total, std::align_val_t(blockAlignment));
#if defined(__linux__)
    // Transparent huge pages for large arena blocks: fewer TLB
    // misses on the streaming/serialization hot paths that walk
    // arena storage. Best-effort hint only (ignored when THP is
    // unavailable or the allocation is not page-aligned); large
    // allocations already arrive via mmap from the allocator.
    if (total >= 256 * 1024)
    {
        (void)::madvise(raw, total, MADV_HUGEPAGE);
    }
#endif
    Block *block = new (raw) Block();
    block->payload = static_cast<char *>(raw) + headerBytes;
    block->capacity = payloadCapacity;
    block->used = 0;
    block->alignment = blockAlignment;
    block->allocation = raw;
    block->allocationSize = total;
    block->next = nullptr;
    return block;
}

void Arena::destroyBlock(Block *block) noexcept
{
    void *raw = block->allocation;
    const size_t total = block->allocationSize;
    const size_t alignment = block->alignment;
    block->~Block();
    ::operator delete(raw, total, std::align_val_t(alignment));
}

void Arena::recordAllocation(size_t usedExtra) noexcept
{
    bytesUsed_ += usedExtra;
    if (bytesUsed_ > bytesUsedHighWater_)
    {
        bytesUsedHighWater_ = bytesUsed_;
    }
    ++allocations_;
}

void *Arena::allocate(size_t bytes, size_t alignment)
{
    if (!isPowerOfTwo(alignment))
    {
        throw std::invalid_argument(
            "Arena::allocate alignment must be a power of two");
    }
    const size_t effectiveBytes = bytes == 0 ? 1 : bytes;
    if (alignment > 1 &&
        effectiveBytes >
            (std::numeric_limits<size_t>::max)() - (alignment - 1))
    {
        throw std::bad_alloc();
    }
    const size_t worstCase = effectiveBytes + (alignment - 1);
    if (worstCase > options_.maxBlock)
    {
        return allocateLarge(effectiveBytes, alignment);
    }
    Block *block = current_ != nullptr ? current_ : head_;
    for (; block != nullptr; block = block->next)
    {
        const size_t remaining = block->capacity - block->used;
        const size_t padding =
            paddingFor(block->payload + block->used, alignment);
        if (padding <= remaining &&
            effectiveBytes <= remaining - padding)
        {
            char *result = block->payload + block->used + padding;
            block->used += padding + effectiveBytes;
            current_ = block;
            recordAllocation(padding + effectiveBytes);
            return result;
        }
    }
    size_t blockSize = nextBlockSize_;
    if (blockSize < worstCase)
    {
        blockSize = worstCase;
    }
    Block *fresh = createBlock(blockSize, blockAlignment_);
    fresh->next = head_;
    head_ = fresh;
    current_ = fresh;
    ++blockCount_;
    bytesReserved_ += fresh->capacity;
    if (nextBlockSize_ < options_.maxBlock)
    {
        nextBlockSize_ =
            nextBlockSize_ > options_.maxBlock / 2
                ? options_.maxBlock
                : nextBlockSize_ * 2;
    }
    const size_t padding = paddingFor(fresh->payload, alignment);
    char *result = fresh->payload + padding;
    fresh->used = padding + effectiveBytes;
    recordAllocation(padding + effectiveBytes);
    return result;
}

void *Arena::allocateLarge(size_t bytes, size_t alignment)
{
    void *ptr = ::operator new(bytes, std::align_val_t(alignment));
    LargeAllocation *node = nullptr;
    try
    {
        node = new LargeAllocation();
    }
    catch (...)
    {
        ::operator delete(ptr, bytes, std::align_val_t(alignment));
        throw;
    }
    node->ptr = ptr;
    node->bytes = bytes;
    node->alignment = alignment;
    node->next = largeHead_;
    largeHead_ = node;
    recordAllocation(bytes);
    ++largeAllocations_;
    return ptr;
}

void Arena::reset() noexcept
{
    runTrackedDestructors();
    freeLargeAllocations();
    pruneRetainedBlocks();
    for (Block *block = head_; block != nullptr; block = block->next)
    {
        block->used = 0;
    }
    current_ = head_;
    bytesUsed_ = 0;
    nextBlockSize_ = options_.initialBlock;
}

void Arena::runTrackedDestructors() noexcept
{
    for (size_t index = tracked_.size(); index > 0; --index)
    {
        const TrackedDtor &entry = tracked_[index - 1];
        try
        {
            entry.destroy(entry.ptr);
        }
        catch (...)
        {
        }
    }
    tracked_.clear();
}

void Arena::freeLargeAllocations() noexcept
{
    LargeAllocation *node = largeHead_;
    while (node != nullptr)
    {
        LargeAllocation *next = node->next;
        ::operator delete(node->ptr,
                          node->bytes,
                          std::align_val_t(node->alignment));
        delete node;
        node = next;
    }
    largeHead_ = nullptr;
}

void Arena::pruneRetainedBlocks() noexcept
{
    size_t retained = 0;
    Block *previous = nullptr;
    Block *block = head_;
    while (block != nullptr)
    {
        if (block->capacity <= options_.maxRetainedBytes - retained)
        {
            retained += block->capacity;
            previous = block;
            block = block->next;
            continue;
        }
        Block *rest = block;
        if (previous != nullptr)
        {
            previous->next = nullptr;
        }
        else
        {
            head_ = nullptr;
        }
        while (rest != nullptr)
        {
            Block *nextBlock = rest->next;
            bytesReserved_ -= rest->capacity;
            --blockCount_;
            destroyBlock(rest);
            rest = nextBlock;
        }
        break;
    }
}

void Arena::releaseAllBlocks() noexcept
{
    Block *block = head_;
    while (block != nullptr)
    {
        Block *next = block->next;
        destroyBlock(block);
        block = next;
    }
    head_ = nullptr;
    current_ = nullptr;
    blockCount_ = 0;
    bytesReserved_ = 0;
}

void Arena::teardown() noexcept
{
    runTrackedDestructors();
    freeLargeAllocations();
    releaseAllBlocks();
    bytesUsed_ = 0;
}

std::string_view Arena::copyString(const char *data, size_t length)
{
    if (length == (std::numeric_limits<size_t>::max)())
    {
        throw std::bad_alloc();
    }
    char *dst =
        static_cast<char *>(allocate(length + 1, alignof(char)));
    if (length > 0)
    {
        std::memcpy(dst, data, length);
    }
    dst[length] = '\0';
    return std::string_view(dst, length);
}

std::string_view Arena::copyString(std::string_view src)
{
    return copyString(src.data(), src.size());
}

std::string_view Arena::createString(std::string_view src)
{
    return copyString(src);
}

}
}
