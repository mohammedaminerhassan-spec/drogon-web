#pragma once
// STATUS: currently DEAD CODE - no translation unit in the repository
// includes or uses SpinLock/SimpleSpinLock (only CMakeLists.txt lists this
// header as a source). Recommended cleanup: remove this file and its
// CMakeLists.txt entry centrally (build files are out of scope for this
// audit's edits). Caveats if it is ever adopted:
//   - <emmintrin.h>/_mm_pause() are x86/x86-64 only; this will not compile
//     on ARM without an arch guard + yield() fallback.
//   - The lock objects are copyable/movable (no = delete), so a copied
//     guard would double-release the flag.
//   - Both spin without an exception-safety or priority-inheritance story;
//     SimpleSpinLock spins with no yield (livelock-prone under contention).
#include <atomic>
#include <emmintrin.h>
#include <thread>

#define LOCK_SPIN 2048

namespace drogon
{
class SpinLock
{
  public:
    inline SpinLock(std::atomic<bool> &flag) : flag_(flag)
    {
        static const int cpu = std::thread::hardware_concurrency();
        int n, i;
        while (1)
        {
            if (!flag_.load() &&
                !flag_.exchange(true, std::memory_order_acquire))
            {
                return;
            }
            if (cpu > 1)
            {
                for (n = 1; n < LOCK_SPIN; n <<= 1)
                {
                    for (i = 0; i < n; ++i)
                    {
                        _mm_pause();
                    }
                    if (!flag_.load() &&
                        !flag_.exchange(true, std::memory_order_acquire))
                    {
                        return;
                    }
                }
            }
            std::this_thread::yield();
        }
    }

    inline ~SpinLock()
    {
        flag_.store(false, std::memory_order_release);
    }

  private:
    std::atomic<bool> &flag_;
};

class SimpleSpinLock
{
  public:
    inline SimpleSpinLock(std::atomic_flag &flag) : flag_(flag)
    {
        while (flag_.test_and_set(std::memory_order_acquire))
        {
            _mm_pause();
        }
    }

    inline ~SimpleSpinLock()
    {
        flag_.clear(std::memory_order_release);
    }

  private:
    std::atomic_flag &flag_;
};

}
