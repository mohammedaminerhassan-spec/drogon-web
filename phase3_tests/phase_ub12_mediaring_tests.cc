// phase_ub12_mediaring_tests.cc — standalone suite for the drogon
// media MediaRingBuffer seqlock (UB-12 batch, finding #3).
//
// The ring publishes a frame then its sequence under a per-slot
// `writing` seqlock. These tests verify a consumer can never observe a
// (sequence, frame) pair that did not come from the same push — i.e. no
// torn / future-frame reads — both for deterministic readAt and under
// concurrent producer/consumer stress. Designed to be ASan/TSan clean.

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

// A frame that self-identifies its push sequence. A torn read (the slot
// publishes sequence S but a frame from a different push) shows up as a
// seq/canary mismatch against the sequence the ring reported.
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

// Deterministic: push a known range, readAt every live sequence, and
// confirm the content matches. Overwritten (too-old) sequences must
// report absent rather than a mismatched frame.
void testReadAtDeterministic()
{
    MediaRingBuffer<Frame> ring(64);  // capacity rounds up to >= 64
    constexpr std::uint64_t kCount = 100;
    for (std::uint64_t i = 1; i <= kCount; ++i)
        ring.push(makeFrame(i));

    CHECK(ring.latestSequence() == kCount);
    const std::uint64_t oldest = ring.oldestSequence();
    CHECK(oldest >= 2);  // capacity < kCount, so the head was overwritten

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
    // A sequence below the oldest retained frame is gone, not torn.
    CHECK(ring.readAt(1) == nullptr);
    CHECK(!ring.contains(1));
    // A never-pushed sequence is absent.
    CHECK(ring.readAt(kCount + 1) == nullptr);
    std::cout << "[ub12] readAt deterministic (oldest=" << oldest << "): done"
              << std::endl;
}

// Concurrent producer/consumer stress. The producer pushes a long run
// of self-identifying frames; the consumer drains them with a cursor and
// asserts every frame it receives matches the sequence the ring reported
// for it. Any torn read increments g_torn. Also exercises the drop path
// (the consumer may lag the producer, so old frames are overwritten).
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
        MediaRingBuffer<Frame>::Cursor cursor;  // nextSequence starts at 1
        while (cursor.nextSequence <= kCount)
        {
            std::uint64_t seq = 0;
            auto frame = ring.read(cursor, &seq);
            if (frame)
            {
                seen.fetch_add(1, std::memory_order_relaxed);
                // The ring said this frame is `seq`; its content must
                // agree, otherwise the seqlock let a torn pair through.
                if (frame->seq != seq || frame->canary != canaryFor(seq))
                    torn.fetch_add(1, std::memory_order_relaxed);
            }
            else if (!producerDone.load(std::memory_order_acquire))
            {
                // Consumer is ahead of the producer; yield rather than
                // spin hot.
                std::this_thread::yield();
            }
        }
    });

    producer.join();
    consumer.join();

    CHECK(torn.load() == 0);
    CHECK(seen.load() > 0);
    // The consumer must have accounted for every sequence (read or
    // dropped-as-overwritten): nextSequence ends past kCount.
    std::cout << "[ub12] concurrent torn-read stress (seen=" << seen.load()
              << ", torn=" << torn.load() << "): done" << std::endl;
}

// Single-slot reuse: push well past the capacity so every slot is
// overwritten many times, then readAt the surviving window. Confirms
// repeated overwrite/publish cycles stay consistent.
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

}  // namespace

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