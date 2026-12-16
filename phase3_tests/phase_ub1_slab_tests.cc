// phase_ub1_slab_tests.cc — standalone suite for ultrantor::SlabAllocator
// (ultrantor batch UB-1: size-class slab memory control).
//
// Covers: round-trips across every size class, 16-byte alignment,
// intrusive LIFO free-list reuse, live-block non-overlap, passthrough
// for blocks above the pooled ceiling, cross-thread free migration,
// and a multithreaded allocate/free smoke under ASan in CI.

#include <ultrantor/utils/SlabAllocator.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <thread>
#include <vector>

namespace
{

int g_failures = 0;

#define CHECK(cond)                                                            \
    do                                                                         \
    {                                                                          \
        if (!(cond))                                                           \
        {                                                                      \
            std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": "        \
                      << #cond << std::endl;                                   \
            ++g_failures;                                                      \
        }                                                                      \
    } while (false)

using ultrantor::SlabAllocator;

void testRoundTripAllClasses()
{
    // Sizes straddling every class boundary plus passthrough sizes.
    const std::vector<std::size_t> sizes = {
        0,      1,      7,      15,     16,     17,     31,     32,
        33,     63,     64,     65,     127,    128,    255,    256,
        1000,   4095,   4096,   4097,   32767,  32768,  65535,  65536,
        65537,  131072, static_cast<std::size_t>(1) << 20};
    for (std::size_t size : sizes)
    {
        void *p = SlabAllocator::allocate(size);
        CHECK(p != nullptr);
        if (p == nullptr)
        {
            continue;
        }
        // All pooled blocks are 16-byte aligned; passthrough blocks
        // come from ::operator new[], which honors max_align_t (>=16).
        CHECK((reinterpret_cast<std::uintptr_t>(p) % 16) == 0);
        // Full-coverage write so ASan sees every byte used.
        std::memset(p, static_cast<int>((size % 251) + 1),
                    size != 0 ? size : 1);
        SlabAllocator::deallocate(p, size);
    }
    std::cout << "[ub1] round-trip across all classes: done" << std::endl;
}

void testLifoReuse()
{
    // Single-threaded intrusive LIFO: the last block freed in a class
    // is the first handed back.
    void *a = SlabAllocator::allocate(64);
    void *b = SlabAllocator::allocate(64);
    CHECK(a != nullptr && b != nullptr);
    CHECK(a != b);
    SlabAllocator::deallocate(a, 64);
    SlabAllocator::deallocate(b, 64);
    void *first = SlabAllocator::allocate(64);
    void *second = SlabAllocator::allocate(64);
    CHECK(first == b);
    CHECK(second == a);
    SlabAllocator::deallocate(first, 64);
    SlabAllocator::deallocate(second, 64);
    std::cout << "[ub1] intrusive LIFO reuse: done" << std::endl;
}

void testNoOverlapLiveBlocks()
{
    struct Live
    {
        void *ptr;
        std::size_t size;
    };
    const std::size_t kClasses[] = {16,   32,    64,    128,   256,
                                    1024, 4096,  16384, 65536};
    constexpr int kPerClass = 24;
    constexpr std::size_t kClassCount = sizeof(kClasses) / sizeof(kClasses[0]);

    std::vector<Live> all;
    all.reserve(kClassCount * kPerClass);
    for (std::size_t size : kClasses)
    {
        for (int i = 0; i < kPerClass; ++i)
        {
            void *p = SlabAllocator::allocate(size);
            CHECK(p != nullptr);
            if (p != nullptr)
            {
                std::memset(p, 0xAB, size);
            }
            all.push_back(Live{p, size});
        }
    }

    auto overlaps = [](const Live &x, const Live &y) {
        if (x.ptr == nullptr || y.ptr == nullptr)
        {
            return false;
        }
        auto *xb = static_cast<char *>(x.ptr);
        auto *yb = static_cast<char *>(y.ptr);
        return xb < yb + static_cast<std::ptrdiff_t>(y.size) &&
               yb < xb + static_cast<std::ptrdiff_t>(x.size);
    };

    // Free every second block of alternating size classes, keeping
    // the rest live as the survivor set.
    std::vector<Live> survivors;
    std::size_t base = 0;
    for (std::size_t classIdx = 0; classIdx < kClassCount; ++classIdx)
    {
        const bool dropEven = (classIdx % 2) == 0;
        // (the per-class size is implicit: live blocks carry their own
        // size in Live::size; the unused local tripped -Werror)
        for (int i = 0; i < kPerClass; ++i)
        {
            const Live &l = all[base + static_cast<std::size_t>(i)];
            if (dropEven && (i % 2) == 0)
            {
                SlabAllocator::deallocate(l.ptr, l.size);
            }
            else
            {
                survivors.push_back(l);
            }
        }
        base += static_cast<std::size_t>(kPerClass);
    }

    // Re-allocate the freed slots with the same sizes and verify no
    // replacement overlaps any survivor.
    std::vector<Live> replacements;
    base = 0;
    for (std::size_t classIdx = 0; classIdx < kClassCount; ++classIdx)
    {
        const bool dropEven = (classIdx % 2) == 0;
        const std::size_t size = kClasses[classIdx];
        for (int i = 0; i < kPerClass; ++i)
        {
            if (dropEven && (i % 2) == 0)
            {
                void *p = SlabAllocator::allocate(size);
                CHECK(p != nullptr);
                if (p != nullptr)
                {
                    std::memset(p, 0xCD, size);
                }
                replacements.push_back(Live{p, size});
            }
        }
        base += static_cast<std::size_t>(kPerClass);
    }
    (void)base;

    for (const Live &r : replacements)
    {
        for (const Live &s : survivors)
        {
            CHECK(!overlaps(r, s));
        }
    }

    for (const Live &r : replacements)
    {
        SlabAllocator::deallocate(r.ptr, r.size);
    }
    for (const Live &s : survivors)
    {
        SlabAllocator::deallocate(s.ptr, s.size);
    }
    std::cout << "[ub1] live-block non-overlap (" << replacements.size()
              << " replacements vs " << survivors.size() << " survivors): done"
              << std::endl;
}

void testPassthrough()
{
    const std::size_t big = 256 * 1024;  // > kMaxPooledBlockSize
    char *p = static_cast<char *>(SlabAllocator::allocate(big));
    CHECK(p != nullptr);
    if (p != nullptr)
    {
        std::memset(p, 0x5A, big);
        CHECK(p[0] == 0x5A);
        CHECK(p[big - 1] == 0x5A);
    }
    SlabAllocator::deallocate(p, big);
    std::cout << "[ub1] passthrough above 64 KiB: done" << std::endl;
}

void testCrossThreadMigration()
{
    // Allocate on this thread, free on a worker, then allocate again:
    // the migrated block lands in the worker's list (abandoned with
    // the worker at exit — harmless by design), and the new
    // allocation must be fully usable. Exercises the documented
    // cross-thread free path.
    void *p = SlabAllocator::allocate(4096);
    CHECK(p != nullptr);
    std::memset(p, 0x11, 4096);
    std::thread worker([p]() { SlabAllocator::deallocate(p, 4096); });
    worker.join();
    void *q = SlabAllocator::allocate(4096);
    CHECK(q != nullptr);
    if (q != nullptr)
    {
        std::memset(q, 0x22, 4096);
        CHECK(static_cast<char *>(q)[4095] == 0x22);
    }
    SlabAllocator::deallocate(q, 4096);
    std::cout << "[ub1] cross-thread free migration: done" << std::endl;
}

void testConcurrentSmoke()
{
    // Four threads hammering mixed classes plus occasional
    // passthrough. No shared state exists by design; this smoke runs
    // under ASan in CI to catch any heap corruption.
    constexpr int kThreads = 4;
    constexpr int kIters = 20000;
    std::vector<std::thread> threads;
    std::atomic<int> failures{0};
    for (int t = 0; t < kThreads; ++t)
    {
        threads.emplace_back([t, &failures]() {
            for (int i = 0; i < kIters; ++i)
            {
                const std::size_t size =
                    16 + static_cast<std::size_t>((i * 7919 + t) % 13) * 4096;
                void *p = SlabAllocator::allocate(size);
                if (p == nullptr)
                {
                    ++failures;
                    continue;
                }
                static_cast<char *>(p)[0] = static_cast<char>(i);
#if defined(__GNUC__) && !defined(__clang__)
                // GCC models the custom slab allocator's returned region
                // as size 0 and false-positives -Wstringop-overflow on
                // this in-bounds write (size >= 16 always, the class is
                // rounded up). Scoped, documented ignore.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wstringop-overflow"
#endif
                static_cast<char *>(p)[size - 1] = static_cast<char>(t);
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif
                if (i % 5000 == 4999)
                {
                    void *big = SlabAllocator::allocate(100 * 1024);
                    if (big != nullptr)
                    {
                        std::memset(big, 0x77, 100 * 1024);
                    }
                    SlabAllocator::deallocate(big, 100 * 1024);
                }
                SlabAllocator::deallocate(p, size);
            }
        });
    }
    for (std::thread &th : threads)
    {
        th.join();
    }
    CHECK(failures.load() == 0);
    std::cout << "[ub1] concurrent smoke (" << kThreads << "x" << kIters
              << " ops): done" << std::endl;
}

}  // namespace

int main()
{
    testRoundTripAllClasses();
    testLifoReuse();
    testNoOverlapLiveBlocks();
    testPassthrough();
    testCrossThreadMigration();
    testConcurrentSmoke();
    if (g_failures != 0)
    {
        std::cerr << "phase_ub1_slab_tests: " << g_failures << " FAILURE(s)"
                  << std::endl;
        return 1;
    }
    std::cout << "phase_ub1_slab_tests: ALL PASS" << std::endl;
    return 0;
}