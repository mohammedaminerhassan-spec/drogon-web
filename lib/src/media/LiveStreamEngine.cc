#include <drogon/media/LiveStreamEngine.h>

#include <algorithm>
#include <cstdio>

namespace drogon
{
namespace media
{

LiveStreamEngine::LiveStreamEngine(std::size_t ringSegments,
                                   std::chrono::milliseconds segmentDuration)
    : ring_(ringSegments), segmentDuration_(segmentDuration)
{
}

void LiveStreamEngine::publishFrame(uint64_t ptsUs,
                                    bool keyFrame,
                                    std::string payload,
                                    uint64_t durationUs)
{
    (void)durationUs;
    bool cut = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!pendingHasFrames_)
        {
            pendingStartPtsUs_ = ptsUs;
            pendingHasFrames_ = true;
        }
        pending_.append(payload);
        pendingLastPtsUs_ = ptsUs;
        const uint64_t elapsedUs =
            pendingLastPtsUs_ >= pendingStartPtsUs_
                ? pendingLastPtsUs_ - pendingStartPtsUs_
                : 0;
        const auto targetUs = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                segmentDuration_)
                .count());
        // Cut on keyframe after at least half the target duration
        // (low-latency cadence), or unconditionally at/after the
        // target duration of media time.
        if (elapsedUs >= targetUs ||
            (keyFrame && targetUs > 0 && elapsedUs >= targetUs / 2 &&
             elapsedUs > 0))
        {
            cut = true;
        }
    }
    if (cut)
        flushSegment();
}

uint64_t LiveStreamEngine::flushSegment()
{
    // The push happens under mutex_: sequence assignment (latest+1)
    // and the ring publish must be atomic with respect to other
    // cutter threads, otherwise two segments could swap order or
    // share a sequence number inside their stored copies.
    std::lock_guard<std::mutex> lock(mutex_);
    if (!pendingHasFrames_ || pending_.empty())
        return 0;
    LiveSegment segment;
    segment.startPtsUs = pendingStartPtsUs_;
    segment.durationUs = pendingLastPtsUs_ >= pendingStartPtsUs_
                             ? pendingLastPtsUs_ - pendingStartPtsUs_
                             : 0;
    segment.data =
        std::make_shared<const std::string>(std::move(pending_));
    pending_.clear();
    pendingHasFrames_ = false;
    segment.sequence = ring_.latestSequence() + 1;
    const uint64_t sequence = ring_.push(segment);
    return sequence;
}

LiveStreamEngine::Subscription LiveStreamEngine::subscribe(
    bool startAtLiveEdge) const
{
    Subscription subscription;
    if (startAtLiveEdge)
    {
        subscription.cursor.nextSequence = ring_.latestSequence() + 1;
    }
    else
    {
        subscription.cursor.nextSequence = ring_.oldestSequence();
    }
    return subscription;
}

std::optional<LiveSegment> LiveStreamEngine::next(
    Subscription &subscription) const
{
    uint64_t sequence = 0;
    auto frame = ring_.read(subscription.cursor, &sequence);
    if (!frame)
        return std::nullopt;
    return *frame;
}

std::string LiveStreamEngine::renderPlaylist() const
{
    const uint64_t latest = ring_.latestSequence();
    const uint64_t oldest = ring_.oldestSequence();
    const double targetSeconds =
        std::chrono::duration<double>(segmentDuration_).count();
    std::string out = "#EXTM3U\n#EXT-X-VERSION:3\n";
    char buf[128];
    std::snprintf(buf,
                  sizeof(buf),
                  "#EXT-X-TARGETDURATION:%llu\n",
                  static_cast<unsigned long long>(
                      targetSeconds > 0 ? (targetSeconds + 0.999) : 1));
    out.append(buf);
    std::snprintf(buf,
                  sizeof(buf),
                  "#EXT-X-MEDIA-SEQUENCE:%llu\n",
                  static_cast<unsigned long long>(oldest));
    out.append(buf);
    // Walk the resident window with a scratch cursor.
    MediaRingBuffer<LiveSegment>::Cursor cursor;
    cursor.nextSequence = oldest;
    for (uint64_t seq = oldest; seq <= latest; ++seq)
    {
        uint64_t readSeq = 0;
        auto segment = ring_.read(cursor, &readSeq);
        if (!segment || readSeq != seq)
            break;
        std::snprintf(buf,
                      sizeof(buf),
                      "#EXTINF:%.3f,\nseg-%llu.bin\n",
                      static_cast<double>(segment->durationUs) / 1e6,
                      static_cast<unsigned long long>(seq));
        out.append(buf);
    }
    return out;
}

std::size_t LiveStreamEngine::segmentCount() const
{
    const uint64_t latest = ring_.latestSequence();
    if (latest == 0)
        return 0;
    const uint64_t oldest = ring_.oldestSequence();
    return static_cast<std::size_t>(latest - oldest + 1);
}

uint64_t LiveStreamEngine::latestSequence() const
{
    return ring_.latestSequence();
}

}  // namespace media
}  // namespace drogon
