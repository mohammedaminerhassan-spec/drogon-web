#include <drogon/media/HlsSegmenter.h>

#include <algorithm>
#include <cstdio>
#include <utility>

namespace drogon
{
namespace media
{

HlsSegmenter::HlsSegmenter(HlsSegmenterOptions options)
    : options_(std::move(options))
{
}

std::optional<LiveSegment> HlsSegmenter::flushLocked(uint64_t endHintUs,
                                                     bool hasEndHint)
{
    if (!pendingHasFrames_ || pending_.empty())
    {
        pendingHasFrames_ = false;
        pendingStartsWithKeyFrame_ = false;
        return std::nullopt;
    }
    uint64_t endPtsUs = pendingEndPtsUs_;
    if (hasEndHint && endHintUs > pendingStartPtsUs_)
        endPtsUs = endHintUs;
    if (endPtsUs < pendingStartPtsUs_)
        endPtsUs = pendingStartPtsUs_;

    LiveSegment segment;
    segment.sequence = nextSequence_++;
    segment.startPtsUs = pendingStartPtsUs_;
    segment.endPtsUs = endPtsUs;
    segment.durationUs = endPtsUs - pendingStartPtsUs_;
    segment.startsWithKeyFrame = pendingStartsWithKeyFrame_;
    segment.discontinuityBefore = discontinuityPending_;
    segment.contentType = options_.contentType;
    segment.byteOffset = nextByteOffset_;
    segment.byteLength = pending_.size();
    nextByteOffset_ += pending_.size();
    segment.data =
        std::make_shared<const std::string>(std::move(pending_));
    pending_.clear();
    pendingHasFrames_ = false;
    pendingStartsWithKeyFrame_ = false;
    discontinuityPending_ = false;
    return segment;
}

std::optional<LiveSegment> HlsSegmenter::appendFrame(
    uint64_t ptsUs,
    uint64_t durationUs,
    bool keyFrame,
    std::shared_ptr<const std::string> payload)
{
    if (!payload)
        return std::nullopt;
    const uint64_t targetUs = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            options_.targetSegmentDuration)
            .count());
    std::optional<LiveSegment> completed;
    if (pendingHasFrames_ && !pending_.empty() && keyFrame &&
        targetUs > 0 && ptsUs >= pendingStartPtsUs_)
    {
        const uint64_t elapsedUs = ptsUs - pendingStartPtsUs_;
        if (elapsedUs >= targetUs ||
            (elapsedUs >= targetUs / 2 && ptsUs >= pendingEndPtsUs_))
        {
            completed = flushLocked(ptsUs, true);
        }
    }
    if (!pendingHasFrames_)
    {
        pendingStartPtsUs_ = ptsUs;
        pendingEndPtsUs_ = ptsUs;
        pendingHasFrames_ = true;
        pendingStartsWithKeyFrame_ = keyFrame;
    }
    pending_.append(*payload);
    const uint64_t frameEndUs = ptsUs + durationUs;
    if (frameEndUs > pendingEndPtsUs_)
        pendingEndPtsUs_ = frameEndUs;
    if (!completed && options_.maxPendingBytes > 0 &&
        pending_.size() > options_.maxPendingBytes)
    {
        completed = flushLocked(0, false);
    }
    return completed;
}

std::optional<LiveSegment> HlsSegmenter::appendFrame(
    const IngestFrame &frame)
{
    return appendFrame(frame.ptsUs,
                       frame.durationUs,
                       frame.keyFrame,
                       frame.payload);
}

std::optional<LiveSegment> HlsSegmenter::flush()
{
    return flushLocked(0, false);
}

void HlsSegmenter::markDiscontinuity()
{
    discontinuityPending_ = true;
}

void HlsSegmenter::reset()
{
    pending_.clear();
    pendingStartPtsUs_ = 0;
    pendingEndPtsUs_ = 0;
    pendingHasFrames_ = false;
    pendingStartsWithKeyFrame_ = false;
    discontinuityPending_ = false;
    nextSequence_ = 1;
    nextByteOffset_ = 0;
}

std::vector<LiveSegment> hlsSlidingWindow(
    const std::vector<LiveSegment> &segments,
    std::size_t windowSize)
{
    if (windowSize == 0 || segments.size() <= windowSize)
        return segments;
    return std::vector<LiveSegment>(
        segments.end() - static_cast<std::ptrdiff_t>(windowSize),
        segments.end());
}

uint64_t hlsSegmentDurationUs(const std::vector<LiveSegment> &segments,
                              std::size_t index,
                              uint64_t fallbackDurationUs)
{
    if (index >= segments.size())
        return fallbackDurationUs;
    const LiveSegment &segment = segments[index];
    if (index + 1 < segments.size() &&
        segments[index + 1].startPtsUs > segment.startPtsUs)
    {
        return segments[index + 1].startPtsUs - segment.startPtsUs;
    }
    if (segment.durationUs > 0)
        return segment.durationUs;
    if (segment.endPtsUs > segment.startPtsUs)
        return segment.endPtsUs - segment.startPtsUs;
    return fallbackDurationUs;
}

std::string renderHlsMediaPlaylist(
    const std::vector<LiveSegment> &segments,
    const HlsPlaylistOptions &options)
{
    const uint64_t fallbackUs = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            options.targetSegmentDuration)
            .count());
    uint64_t fallback = fallbackUs != 0 ? fallbackUs : 1000000ull;

    const std::size_t windowStart =
        (options.windowSegments > 0 &&
         segments.size() > options.windowSegments)
            ? segments.size() - options.windowSegments
            : 0;
    uint64_t discontinuitySequence = 0;
    for (std::size_t i = 0; i < windowStart; ++i)
    {
        if (segments[i].discontinuityBefore)
            discontinuitySequence += 1;
    }

    uint64_t maxDurationUs = 0;
    for (std::size_t i = windowStart; i < segments.size(); ++i)
    {
        const uint64_t durationUs =
            hlsSegmentDurationUs(segments, i, fallback);
        if (durationUs > maxDurationUs)
            maxDurationUs = durationUs;
    }
    uint64_t targetSeconds = (maxDurationUs + 999999ull) / 1000000ull;
    if (targetSeconds == 0)
        targetSeconds = 1;

    std::string out = "#EXTM3U\n";
    char buf[192];
    std::snprintf(buf,
                  sizeof(buf),
                  "#EXT-X-VERSION:%d\n",
                  options.byteRange ? 4 : 3);
    out.append(buf);
    std::snprintf(buf,
                  sizeof(buf),
                  "#EXT-X-TARGETDURATION:%llu\n",
                  static_cast<unsigned long long>(targetSeconds));
    out.append(buf);
    const uint64_t mediaSequence =
        windowStart < segments.size() ? segments[windowStart].sequence : 0;
    std::snprintf(buf,
                  sizeof(buf),
                  "#EXT-X-MEDIA-SEQUENCE:%llu\n",
                  static_cast<unsigned long long>(mediaSequence));
    out.append(buf);
    if (discontinuitySequence > 0)
    {
        std::snprintf(buf,
                      sizeof(buf),
                      "#EXT-X-DISCONTINUITY-SEQUENCE:%llu\n",
                      static_cast<unsigned long long>(
                          discontinuitySequence));
        out.append(buf);
    }
    if (options.ended)
    {
        out.append("#EXT-X-PLAYLIST-TYPE:VOD\n");
    }
    else if (options.eventMode)
    {
        out.append("#EXT-X-PLAYLIST-TYPE:EVENT\n");
    }

    for (std::size_t i = windowStart; i < segments.size(); ++i)
    {
        const LiveSegment &segment = segments[i];
        if (segment.discontinuityBefore)
            out.append("#EXT-X-DISCONTINUITY\n");
        const uint64_t durationUs =
            hlsSegmentDurationUs(segments, i, fallback);
        std::snprintf(buf,
                      sizeof(buf),
                      "#EXTINF:%.3f,\n",
                      static_cast<double>(durationUs) / 1e6);
        out.append(buf);
        if (options.byteRange && segment.byteLength > 0)
        {
            std::snprintf(buf,
                          sizeof(buf),
                          "#EXT-X-BYTERANGE:%llu@%llu\n",
                          static_cast<unsigned long long>(
                              segment.byteLength),
                          static_cast<unsigned long long>(
                              segment.byteOffset));
            out.append(buf);
        }
        out.append(options.segmentUriPrefix);
        std::snprintf(buf,
                      sizeof(buf),
                      "seg-%llu.%s\n",
                      static_cast<unsigned long long>(segment.sequence),
                      options.segmentExtension.c_str());
        out.append(buf);
    }
    if (options.ended)
        out.append("#EXT-X-ENDLIST\n");
    return out;
}

std::string renderHlsMasterPlaylist(
    const std::vector<HlsRendition> &renditions)
{
    std::string out = "#EXTM3U\n#EXT-X-VERSION:6\n";
    char buf[512];
    for (const auto &rendition : renditions)
    {
        if (rendition.uri.empty())
            continue;
        std::string tag = "#EXT-X-STREAM-INF:BANDWIDTH=";
        tag.append(rendition.bandwidth > 0
                       ? std::to_string(rendition.bandwidth)
                       : std::string{"64000"});
        if (rendition.width > 0 && rendition.height > 0)
        {
            std::snprintf(buf,
                          sizeof(buf),
                          ",RESOLUTION=%ux%u",
                          rendition.width,
                          rendition.height);
            tag.append(buf);
        }
        if (!rendition.codecs.empty())
        {
            tag.append(",CODECS=\"");
            tag.append(rendition.codecs);
            tag.append("\"");
        }
        if (rendition.frameRate > 0.0)
        {
            std::snprintf(buf,
                          sizeof(buf),
                          ",FRAME-RATE=%.3f",
                          rendition.frameRate);
            tag.append(buf);
        }
        tag.push_back('\n');
        tag.append(rendition.uri);
        tag.push_back('\n');
        out.append(tag);
    }
    return out;
}

}
}
