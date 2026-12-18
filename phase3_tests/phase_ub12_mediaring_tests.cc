
#include <drogon/media/MediaRingBuffer.h>

#include <atomic>
#include <cstdint>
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

using drogon::media::MediaRingBuffer;

struct Frame
{
    std::uint64_t seq{0};
    std::uint64_t canary{0};
};

static std::uint64_t canaryFor(std::uint64_t seq)
{
    return seq * 0x9E3779B97F4A7C15ull + 0xD1B54A32D192ED03ull;
}

static Frame makeFrame(std::uint64_t seq)
{
    return Frame{seq, canaryFor(seq)};
}

void testReadAtDeterministic()
{
    MediaRingBuffer<Frame> ring(64);
    constexpr std::uint64_t kCount = 100;
    for (std::uint64_t i = 1; i <= kCount; ++i)
        ring.push(makeFrame(i));

    CHECK(ring.latestSequence() == kCount);
    const std::uint64_t oldest = ring.oldestSequence();
    CHECK(oldest >= 2);

    for (std::uint64_t s = oldest; s <= kCount; ++s)
    {
        auto frame = ring.readAt(s);
        CHECK(frame != nullptr);
        if (frame)
        {
            CHECK(frame->seq == s);
            CHECK(frame->canary == canaryFor(s));
            CHECK(ring.contains(s));
        }
    }
    CHECK(ring.readAt(1) == nullptr);
    CHECK(!ring.contains(1));
    CHECK(ring.readAt(kCount + 1) == nullptr);
    std::cout << "[ub12] readAt deterministic (oldest=" << oldest << "): done"
              << std::endl;
}

void testConcurrentTornReadStress()
{
    MediaRingBuffer<Frame> ring(64);
    constexpr std::uint64_t kCount = 100000;
    std::atomic<bool> producerDone{false};
    std::atomic<std::uint64_t> torn{0};
    std::atomic<std::uint64_t> seen{0};

    std::thread producer([&]() {
        for (std::uint64_t i = 1; i <= kCount; ++i)
            ring.push(makeFrame(i));
        producerDone.store(true, std::memory_order_release);
    });

    std::thread consumer([&]() {
        MediaRingBuffer<Frame>::Cursor cursor;
        while (cursor.nextSequence <= kCount)
        {
            std::uint64_t seq = 0;
            auto frame = ring.read(cursor, &seq);
            if (frame)
            {
                seen.fetch_add(1, std::memory_order_relaxed);
                if (frame->seq != seq || frame->canary != canaryFor(seq))
                    torn.fetch_add(1, std::memory_order_relaxed);
            }
            else if (!producerDone.load(std::memory_order_acquire))
            {
                std::this_thread::yield();
            }
        }
    });

    producer.join();
    consumer.join();

    CHECK(torn.load() == 0);
    CHECK(seen.load() > 0);
    std::cout << "[ub12] concurrent torn-read stress (seen=" << seen.load()
              << ", torn=" << torn.load() << "): done" << std::endl;
}

void testRepeatedOverwrite()
{
    MediaRingBuffer<Frame> ring(16);
    constexpr std::uint64_t kRounds = 1000;
    for (std::uint64_t round = 0; round < kRounds; ++round)
    {
        for (std::uint64_t i = 0; i < 16; ++i)
        {
            const std::uint64_t seq = round * 16 + i + 1;
            ring.push(makeFrame(seq));
        }
    }
    const std::uint64_t latest = ring.latestSequence();
    CHECK(latest == kRounds * 16);
    const std::uint64_t oldest = ring.oldestSequence();
    for (std::uint64_t s = oldest; s <= latest; ++s)
    {
        auto frame = ring.readAt(s);
        CHECK(frame != nullptr);
        if (frame)
            CHECK(frame->seq == s && frame->canary == canaryFor(s));
    }
    std::cout << "[ub12] repeated overwrite window (" << oldest << ".."
              << latest << "): done" << std::endl;
}

}

int main()
{
    testReadAtDeterministic();
    testRepeatedOverwrite();
    testConcurrentTornReadStress();
    if (g_failures != 0)
    {
        std::cerr << "phase_ub12_mediaring_tests: " << g_failures
                  << " FAILURE(s)" << std::endl;
        return 1;
    }
    std::cout << "phase_ub12_mediaring_tests: ALL PASS" << std::endl;
    return 0;
}