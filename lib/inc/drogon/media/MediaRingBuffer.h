#pragma once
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
        std::atomic<uint64_t> writing{0};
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
    uint64_t latestSequence() const
    {
        return writeSequence_.load(std::memory_order_acquire);
    }
    uint64_t oldestSequence() const
    {
        const uint64_t latest = latestSequence();
        if (latest == 0)
            return 1;
        return latest >= slots_.size() ? latest - slots_.size() + 1 : 1;
    }
    uint64_t push(T value)
    {
        const uint64_t sequence =
            writeSequence_.fetch_add(1, std::memory_order_acq_rel) + 1;
        Slot &slot = *slots_[sequence &
                             static_cast<uint64_t>(mask_)];
        slot.writing.fetch_add(1, std::memory_order_acq_rel);
        slot.frame.store(std::make_shared<const T>(std::move(value)),
                         std::memory_order_relaxed);
        slot.sequence.store(sequence, std::memory_order_release);
        slot.writing.fetch_add(1, std::memory_order_release);
        return sequence;
    }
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
            std::shared_ptr<const T> frame;
            const SlotReadOutcome outcome =
                readSlot(slot, current, frame);
            if (outcome == SlotReadOutcome::Retry)
                continue;
            if (outcome == SlotReadOutcome::Unavailable)
            {
                ++cursor.dropped;
                cursor.nextSequence = current + 1;
                continue;
            }
            cursor.nextSequence = current + 1;
            if (sequenceOut != nullptr)
                *sequenceOut = current;
            return std::move(frame);
        }
        return nullptr;
    }
    std::shared_ptr<const T> readAt(uint64_t sequence) const
    {
        if (sequence == 0 || sequence < oldestSequence() ||
            sequence > latestSequence())
            return nullptr;
        const Slot &slot =
            *slots_[sequence & static_cast<uint64_t>(mask_)];
        std::shared_ptr<const T> frame;
        if (readSlot(slot, sequence, frame) !=
            SlotReadOutcome::Available)
            return nullptr;
        return frame;
    }
    bool contains(uint64_t sequence) const
    {
        return readAt(sequence) != nullptr;
    }

  private:
    enum class SlotReadOutcome
    {
        Available,
        Unavailable,
        Retry
    };

    SlotReadOutcome readSlot(const Slot &slot,
                             uint64_t wanted,
                             std::shared_ptr<const T> &frame) const
    {
        for (int attempt = 0; attempt < 4; ++attempt)
        {
            const uint64_t begin =
                slot.writing.load(std::memory_order_acquire);
            if ((begin & 1u) != 0)
                continue;
            const uint64_t seq =
                slot.sequence.load(std::memory_order_acquire);
            auto loaded = slot.frame.load(std::memory_order_acquire);
            std::atomic_thread_fence(std::memory_order_acquire);
            const uint64_t end =
                slot.writing.load(std::memory_order_relaxed);
            if (begin != end)
                continue;
            if (seq != wanted || !loaded)
                return SlotReadOutcome::Unavailable;
            frame = std::move(loaded);
            return SlotReadOutcome::Available;
        }
        return SlotReadOutcome::Retry;
    }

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
struct MediaFrame
{
    uint64_t ptsUs{0};
    uint64_t durationUs{0};
    bool keyFrame{false};
    std::shared_ptr<const std::string> payload;
    uint64_t dtsUs{0};
    bool hasDts{false};
    std::string sourceId;
};

}
}