#pragma once
#include <drogon/exports.h>
#include <drogon/media/MediaRingBuffer.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

namespace drogon
{
namespace media
{

struct LiveSegment
{
    uint64_t sequence{0};
    uint64_t startPtsUs{0};
    uint64_t durationUs{0};
    std::shared_ptr<const std::string> data;
    std::string contentType{"application/octet-stream"};
};

class DROGON_EXPORT LiveStreamEngine
{
  public:
    using Clock = std::chrono::steady_clock;

    explicit LiveStreamEngine(
        std::size_t ringSegments = 64,
        std::chrono::milliseconds segmentDuration = std::chrono::seconds(2));

    LiveStreamEngine(const LiveStreamEngine &) = delete;
    LiveStreamEngine &operator=(const LiveStreamEngine &) = delete;
    void publishFrame(uint64_t ptsUs,
                      bool keyFrame,
                      std::string payload,
                      uint64_t durationUs = 0);
    uint64_t flushSegment();

    struct Subscription
    {
        MediaRingBuffer<LiveSegment>::Cursor cursor;
    };
    Subscription subscribe(bool startAtLiveEdge = false) const;
    std::optional<LiveSegment> next(Subscription &subscription) const;
    std::string renderPlaylist() const;

    std::size_t segmentCount() const;
    uint64_t latestSequence() const;

  private:
    MediaRingBuffer<LiveSegment> ring_;
    const std::chrono::milliseconds segmentDuration_;
    mutable std::mutex mutex_;
    std::string pending_;
    uint64_t pendingStartPtsUs_{0};
    uint64_t pendingLastPtsUs_{0};
    bool pendingHasFrames_{false};
};

}
}
