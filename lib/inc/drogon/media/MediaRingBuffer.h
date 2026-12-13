#pragma once

// Lock-free single-producer/multi-consumer broadcast ring for media
// frames and segments.
//
// Semantics are fan-out, not competing-consumer: every Cursor sees
// every item in publish order. The producer never blocks; when it
// laps a slow consumer the consumer's next read jumps to the oldest
// still-resident item and the gap is accounted in Cursor::dropped.
// Items are held as shared_ptr<const T>, so a reader keeps its frame
// alive after the slot is overwritten (ref-counted frames), and the
// producer's overwrite only replaces the slot's pointer.
//
// Threading: push() is single-producer (call externally serialized
// if several producer threads exist). read() may be called from any
// number of threads, each with its own Cursor (a Cursor itself must
// not be read concurrently). All atomics are lock-free operations on
// the hot path; slots are cache-line aligned.

#include <drogon/exports.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace drogon
{
namespace media
{

template <typename T>
class MediaRingBuffer
{
  public:
    struct alignas(64) Slot
    {
        std::atomic<uint64_t> sequence{0};
        std::atomic<std::shared_ptr<const T>> frame;
    };

    struct Cursor
    {
        uint64_t nextSequence{1};
        uint64_t dropped{0};
    };

    explicit MediaRingBuffer(std::size_t capacityPow2)
        : slots_(roundUpPow2(capacityPow2)), mask_(slots_.size() - 1)
    {
        for (auto &slot : slots_)
            slot = std::make_unique<Slot>();
    }

    MediaRingBuffer(const MediaRingBuffer &) = delete;
    MediaRingBuffer &operator=(const MediaRingBuffer &) = delete;

    std::size_t capacity() const
    {
        return slots_.size();
    }

    // Sequence of the most recently published item (0 when empty).
    uint64_t latestSequence() const
    {
        return writeSequence_.load(std::memory_order_acquire);
    }

    // Sequence of the oldest item still resident in the ring.
    uint64_t oldestSequence() const
    {
        const uint64_t latest = latestSequence();
        if (latest == 0)
            return 1;
        return latest >= slots_.size() ? latest - slots_.size() + 1 : 1;
    }

    // Publishes one item. Returns its 1-based sequence number.
    uint64_t push(T value)
    {
        const uint64_t sequence =
            writeSequence_.fetch_add(1, std::memory_order_acq_rel) + 1;
        Slot &slot = *slots_[sequence &
                             static_cast<uint64_t>(mask_)];
        slot.frame.store(std::make_shared<const T>(std::move(value)),
                         std::memory_order_release);
        slot.sequence.store(sequence, std::memory_order_release);
        return sequence;
    }

    // Reads the next unread item for `cursor`. Returns nullptr when
    // caught up. On return *sequenceOut (when given) holds the
    // item's sequence and cursor.nextSequence has advanced past it.
    // If the producer lapped this cursor, the gap is added to
    // cursor.dropped and reading resumes at the oldest resident
    // item.
    std::shared_ptr<const T> read(Cursor &cursor,
                                  uint64_t *sequenceOut = nullptr) const
    {
        for (int attempt = 0; attempt < 4; ++attempt)
        {
            uint64_t current = cursor.nextSequence;
            const uint64_t latest = latestSequence();
            if (current > latest)
                return nullptr;
            const uint64_t oldest = oldestSequence();
            if (current < oldest)
            {
                cursor.dropped += oldest - current;
                current = oldest;
            }
            const Slot &slot = *slots_[current &
                                       static_cast<uint64_t>(mask_)];
            if (slot.sequence.load(std::memory_order_acquire) != current)
            {
                // Overwritten between the bounds check and the slot
                // load (or a torn publish): count one drop and retry
                // from the next sequence.
                ++cursor.dropped;
                cursor.nextSequence = current + 1;
                continue;
            }
            auto frame = slot.frame.load(std::memory_order_acquire);
            if (!frame)
            {
                ++cursor.dropped;
                cursor.nextSequence = current + 1;
                continue;
            }
            // Re-validate: the publish may have been overwritten
            // while we loaded the frame pointer.
            if (slot.sequence.load(std::memory_order_acquire) != current)
            {
                ++cursor.dropped;
                cursor.nextSequence = current + 1;
                continue;
            }
            cursor.nextSequence = current + 1;
            if (sequenceOut != nullptr)
                *sequenceOut = current;
            return frame;
        }
        return nullptr;
    }

  private:
    static std::size_t roundUpPow2(std::size_t value)
    {
        std::size_t result = 16;
        while (result < value)
            result <<= 1;
        return result;
    }

    std::vector<std::unique_ptr<Slot>> slots_;
    const std::size_t mask_;
    alignas(64) std::atomic<uint64_t> writeSequence_{0};
};

// One video/audio frame as published by capture or transcoding.
// Payload is shared so fan-out readers never copy media bytes.
struct MediaFrame
{
    uint64_t ptsUs{0};
    uint64_t durationUs{0};
    bool keyFrame{false};
    std::shared_ptr<const std::string> payload;
};

}  // namespace media
}  // namespace drogon
