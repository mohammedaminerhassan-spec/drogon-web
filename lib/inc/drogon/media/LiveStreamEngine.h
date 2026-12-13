#pragma once

// Segment-cutting live streaming core for LL-HLS/DASH-style delivery.
//
// A producer (capture/transcoder thread) publishes frames via
// publishFrame(); the engine accumulates them into segments and
// cuts a segment when either `segmentDuration` of media time has
// elapsed or a keyframe arrives after at least half the target
// duration (low-latency segment cadence). Finished segments enter
// a MediaRingBuffer where HTTP handlers fan them out to any number
// of viewers, typically as a long-lived chunked/streaming response
// (see drogon::SseEmitter-style sink patterns) or per-segment GETs
// addressed by renderPlaylist() URIs.
//
// Transport is deliberately not baked in: serve segments over
// HTTP/1.1 chunked, HTTP/2 DATA (Http2Server async streams), or
// plain per-segment downloads. Optional ffmpeg/srt integration is
// reserved behind DROGON_USE_FFMPEG / DROGON_USE_SRT (see
// LiveStreamEngine.cc); the core engine has no external deps.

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

    // Producer entry point. Thread-safe; frames may arrive from a
    // capture or transcoder thread. Payload is moved/copied into
    // the segment under construction (one copy per frame).
    void publishFrame(uint64_t ptsUs,
                      bool keyFrame,
                      std::string payload,
                      uint64_t durationUs = 0);

    // Flushes the in-progress segment (if any) into the ring.
    // Returns its sequence, or 0 when nothing was pending.
    uint64_t flushSegment();

    struct Subscription
    {
        MediaRingBuffer<LiveSegment>::Cursor cursor;
    };

    // New subscription positioned at the oldest resident segment
    // (catch-up) or at the live edge (startAtLiveEdge=true).
    Subscription subscribe(bool startAtLiveEdge = false) const;

    // Next segment for this subscription, if available.
    std::optional<LiveSegment> next(Subscription &subscription) const;

    // Renders an HLS media playlist (#EXTM3U) covering the resident
    // window. Segment URIs are "seg-<sequence>.bin"; map them to
    // handler routes in the embedding application.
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

}  // namespace media
}  // namespace drogon
