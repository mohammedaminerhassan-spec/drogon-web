#pragma once
#include <drogon/exports.h>
#include <drogon/media/LiveStreamEngine.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace drogon
{
namespace media
{
struct HlsSegmenterOptions
{
    std::chrono::milliseconds targetSegmentDuration{
        std::chrono::seconds(2)};
    std::size_t maxPendingBytes{16ull << 20};
    std::string contentType{"video/mp2t"};
};

class DROGON_EXPORT HlsSegmenter
{
  public:
    explicit HlsSegmenter(HlsSegmenterOptions options = {});
    std::optional<LiveSegment> appendFrame(
        uint64_t ptsUs,
        uint64_t durationUs,
        bool keyFrame,
        std::shared_ptr<const std::string> payload);
    std::optional<LiveSegment> appendFrame(const IngestFrame &frame);
    std::optional<LiveSegment> flush();
    void markDiscontinuity();
    void reset();

    std::size_t pendingBytes() const
    {
        return pending_.size();
    }
    bool hasPendingFrames() const
    {
        return pendingHasFrames_;
    }
    const HlsSegmenterOptions &options() const
    {
        return options_;
    }
    uint64_t nextSequence() const
    {
        return nextSequence_;
    }

  private:
    std::optional<LiveSegment> flushLocked(uint64_t endHintUs,
                                           bool hasEndHint);
    HlsSegmenterOptions options_;
    std::string pending_;
    uint64_t pendingStartPtsUs_{0};
    uint64_t pendingEndPtsUs_{0};
    bool pendingHasFrames_{false};
    bool pendingStartsWithKeyFrame_{false};
    bool discontinuityPending_{false};
    uint64_t nextSequence_{1};
    uint64_t nextByteOffset_{0};
};

struct HlsPlaylistOptions
{
    std::size_t windowSegments{0};
    bool ended{false};
    bool eventMode{false};
    bool byteRange{false};
    std::string segmentUriPrefix;
    std::string segmentExtension{"bin"};
    std::chrono::milliseconds targetSegmentDuration{
        std::chrono::seconds(2)};
};

struct HlsRendition
{
    std::string name;
    std::string uri;
    uint64_t bandwidth{0};
    uint32_t width{0};
    uint32_t height{0};
    std::string codecs;
    double frameRate{0.0};
};
DROGON_EXPORT std::vector<LiveSegment> hlsSlidingWindow(
    const std::vector<LiveSegment> &segments,
    std::size_t windowSize);
DROGON_EXPORT std::string renderHlsMediaPlaylist(
    const std::vector<LiveSegment> &segments,
    const HlsPlaylistOptions &options);
DROGON_EXPORT std::string renderHlsMasterPlaylist(
    const std::vector<HlsRendition> &renditions);
DROGON_EXPORT uint64_t hlsSegmentDurationUs(
    const std::vector<LiveSegment> &segments,
    std::size_t index,
    uint64_t fallbackDurationUs);

}
}
