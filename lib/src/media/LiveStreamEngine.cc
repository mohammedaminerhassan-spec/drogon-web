#include <drogon/media/LiveStreamEngine.h>

#include <algorithm>
#include <cstdio>
#include <utility>

namespace drogon
{
namespace media
{

LiveStreamEngine::ChannelState::ChannelState(const ChannelOptions &options)
    : ring(options.ringSegments), options(options)
{
}

LiveStreamEngine::LiveStreamEngine(std::size_t ringSegments,
                                   std::chrono::milliseconds segmentDuration)
    : segmentDuration_(segmentDuration),
      ringSegments_(ringSegments),
      engineOptions_(EngineOptions{ringSegments,
                                   segmentDuration,
                                   4ull << 20,
                                   16ull << 20,
                                   std::string{"application/octet-stream"},
                                   std::string{"default"}})
{
    defaultChannelName_ = engineOptions_.defaultChannelName;
    auto state = std::make_shared<ChannelState>(defaultChannelOptions());
    std::lock_guard<std::mutex> lock(channelsMutex_);
    channels_[defaultChannelName_] = std::move(state);
}

LiveStreamEngine::LiveStreamEngine(const EngineOptions &options)
    : segmentDuration_(options.segmentDuration),
      ringSegments_(options.ringSegments),
      engineOptions_(options)
{
    defaultChannelName_ = isValidChannelName(options.defaultChannelName)
                              ? options.defaultChannelName
                              : std::string{"default"};
    auto state = std::make_shared<ChannelState>(defaultChannelOptions());
    std::lock_guard<std::mutex> lock(channelsMutex_);
    channels_[defaultChannelName_] = std::move(state);
}

ChannelOptions LiveStreamEngine::defaultChannelOptions() const
{
    ChannelOptions options;
    options.ringSegments = engineOptions_.ringSegments;
    options.contentType = engineOptions_.contentType;
    options.perSubscriberCapBytes = engineOptions_.perSubscriberCapBytes;
    options.maxPendingSegmentBytes =
        engineOptions_.maxPendingSegmentBytes;
    return options;
}

std::shared_ptr<LiveStreamEngine::ChannelState>
LiveStreamEngine::lookupChannel(const std::string &name) const
{
    std::lock_guard<std::mutex> lock(channelsMutex_);
    auto it = channels_.find(name);
    if (it == channels_.end())
        return nullptr;
    return it->second;
}

std::shared_ptr<LiveStreamEngine::ChannelState>
LiveStreamEngine::ensureChannel(const std::string &name,
                                const ChannelOptions &options)
{
    std::lock_guard<std::mutex> lock(channelsMutex_);
    auto it = channels_.find(name);
    if (it != channels_.end())
        return it->second;
    // Bound the number of auto-created channels so an ingest stream
    // cannot grow channel state (and RSS) without limit. 0 = no
    // bound. See EngineOptions::maxChannels.
    if (engineOptions_.maxChannels > 0 &&
        channels_.size() >= engineOptions_.maxChannels)
        return nullptr;
    auto state = std::make_shared<ChannelState>(options);
    channels_[name] = state;
    return state;
}

uint64_t LiveStreamEngine::flushPendingLocked(ChannelState &state,
                                              const std::string &channelName,
                                              uint64_t endHintUs,
                                              bool hasEndHint)
{
    if (!state.pendingHasFrames)
        return 0;
    if (state.pending.empty())
    {
        state.pendingHasFrames = false;
        state.pendingStartsWithKeyFrame = false;
        return 0;
    }
    uint64_t endPtsUs = state.pendingEndPtsUs;
    if (hasEndHint && endHintUs > state.pendingStartPtsUs)
        endPtsUs = endHintUs;
    if (endPtsUs < state.pendingStartPtsUs)
        endPtsUs = state.pendingStartPtsUs;

    LiveSegment segment;
    segment.sequence = state.ring.latestSequence() + 1;
    segment.startPtsUs = state.pendingStartPtsUs;
    segment.endPtsUs = endPtsUs;
    segment.durationUs = endPtsUs - state.pendingStartPtsUs;
    segment.data =
        std::make_shared<const std::string>(std::move(state.pending));
    state.pending.clear();
    segment.startsWithKeyFrame = state.pendingStartsWithKeyFrame;
    segment.discontinuityBefore = state.discontinuityPending;
    segment.sourceEpoch = state.sourceEpoch;
    segment.channel = channelName;
    segment.contentType = state.options.contentType;
    state.pendingHasFrames = false;
    state.pendingStartsWithKeyFrame = false;
    state.discontinuityPending = false;
    state.publishedSegments.fetch_add(1, std::memory_order_relaxed);
    return state.ring.push(std::move(segment));
}

bool LiveStreamEngine::publishToState(ChannelState &state,
                                      const std::string &channelName,
                                      const IngestFrame &frame)
{
    if (!frame.payload)
        return false;
    std::lock_guard<std::mutex> lock(state.mutex);
    if (state.ended)
        return false;

    uint64_t ptsUs = frame.ptsUs;
    if (state.hasLastPts && ptsUs < state.lastPtsUs)
    {
        state.nonMonotonicFrames.fetch_add(1, std::memory_order_relaxed);
        ptsUs = state.lastPtsUs;
    }

    const uint64_t targetUs = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            segmentDuration_)
            .count());
    if (state.pendingHasFrames && !state.pending.empty() &&
        frame.keyFrame && targetUs > 0 &&
        ptsUs >= state.pendingStartPtsUs)
    {
        const uint64_t elapsedUs = ptsUs - state.pendingStartPtsUs;
        if (elapsedUs >= targetUs ||
            (elapsedUs >= targetUs / 2 &&
             ptsUs >= state.pendingEndPtsUs))
        {
            flushPendingLocked(state, channelName, ptsUs, true);
        }
    }

    if (!state.pendingHasFrames)
    {
        state.pendingStartPtsUs = ptsUs;
        state.pendingEndPtsUs = ptsUs;
        state.pendingHasFrames = true;
        state.pendingStartsWithKeyFrame = frame.keyFrame;
    }
    state.pending.append(*frame.payload);
    const uint64_t frameEndUs = ptsUs + frame.durationUs;
    if (frameEndUs > state.pendingEndPtsUs)
        state.pendingEndPtsUs = frameEndUs;
    state.lastPtsUs = ptsUs;
    state.hasLastPts = true;
    state.publishedFrames.fetch_add(1, std::memory_order_relaxed);

    if (state.options.maxPendingSegmentBytes > 0 &&
        state.pending.size() > state.options.maxPendingSegmentBytes)
    {
        flushPendingLocked(state, channelName, 0, false);
    }
    return true;
}

void LiveStreamEngine::publishFrame(uint64_t ptsUs,
                                    bool keyFrame,
                                    std::string payload,
                                    uint64_t durationUs)
{
    IngestFrame frame;
    frame.ptsUs = ptsUs;
    frame.durationUs = durationUs;
    frame.keyFrame = keyFrame;
    frame.payload =
        std::make_shared<const std::string>(std::move(payload));
    publishFrameTo(defaultChannelName_, frame);
}

bool LiveStreamEngine::publishFrame(const IngestFrame &frame)
{
    return publishFrameTo(defaultChannelName_, frame);
}

bool LiveStreamEngine::publishFrameTo(const std::string &channel,
                                      const IngestFrame &frame)
{
    if (!isValidChannelName(channel))
        return false;
    auto state = ensureChannel(channel, defaultChannelOptions());
    if (!state)
        return false;  // channel bound reached (EngineOptions::maxChannels)
    return publishToState(*state, channel, frame);
}

uint64_t LiveStreamEngine::flushSegment()
{
    return flushSegmentTo(defaultChannelName_);
}

uint64_t LiveStreamEngine::flushSegmentTo(const std::string &channel)
{
    auto state = lookupChannel(channel);
    if (!state)
        return 0;
    std::lock_guard<std::mutex> lock(state->mutex);
    return flushPendingLocked(*state, channel, 0, false);
}

void LiveStreamEngine::markDiscontinuity(const std::string &channel)
{
    auto state = lookupChannel(channel);
    if (!state)
        return;
    std::lock_guard<std::mutex> lock(state->mutex);
    state->discontinuityPending = true;
}

void LiveStreamEngine::markDiscontinuity()
{
    markDiscontinuity(defaultChannelName_);
}

uint64_t LiveStreamEngine::switchSource(const std::string &channel)
{
    if (!isValidChannelName(channel))
        return 0;
    auto state = ensureChannel(channel, defaultChannelOptions());
    if (!state)
        return 0;  // channel bound reached (EngineOptions::maxChannels)
    std::lock_guard<std::mutex> lock(state->mutex);
    flushPendingLocked(*state, channel, 0, false);
    state->sourceEpoch += 1;
    state->ended = false;
    state->discontinuityPending = true;
    return state->sourceEpoch;
}

uint64_t LiveStreamEngine::switchSource()
{
    return switchSource(defaultChannelName_);
}

void LiveStreamEngine::endStreamTo(const std::string &channel)
{
    auto state = lookupChannel(channel);
    if (!state)
        return;
    std::lock_guard<std::mutex> lock(state->mutex);
    flushPendingLocked(*state, channel, 0, false);
    state->ended = true;
}

void LiveStreamEngine::endStream()
{
    endStreamTo(defaultChannelName_);
}

bool LiveStreamEngine::isEnded(const std::string &channel) const
{
    auto state = lookupChannel(channel);
    if (!state)
        return false;
    std::lock_guard<std::mutex> lock(state->mutex);
    return state->ended;
}

bool LiveStreamEngine::isEnded() const
{
    return isEnded(defaultChannelName_);
}

uint64_t LiveStreamEngine::sourceEpoch(const std::string &channel) const
{
    auto state = lookupChannel(channel);
    if (!state)
        return 0;
    std::lock_guard<std::mutex> lock(state->mutex);
    return state->sourceEpoch;
}

bool LiveStreamEngine::registerChannel(const std::string &name,
                                       const ChannelOptions &options)
{
    if (!isValidChannelName(name))
        return false;
    std::lock_guard<std::mutex> lock(channelsMutex_);
    if (channels_.find(name) != channels_.end())
        return false;
    // Same bound as auto-creation; see EngineOptions::maxChannels.
    if (engineOptions_.maxChannels > 0 &&
        channels_.size() >= engineOptions_.maxChannels)
        return false;
    channels_[name] = std::make_shared<ChannelState>(options);
    return true;
}

bool LiveStreamEngine::hasChannel(const std::string &name) const
{
    std::lock_guard<std::mutex> lock(channelsMutex_);
    return channels_.find(name) != channels_.end();
}

bool LiveStreamEngine::removeChannel(const std::string &name)
{
    if (name == defaultChannelName_)
        return false;
    std::lock_guard<std::mutex> lock(channelsMutex_);
    return channels_.erase(name) > 0;
}

std::vector<std::string> LiveStreamEngine::channelNames() const
{
    std::vector<std::string> names;
    {
        std::lock_guard<std::mutex> lock(channelsMutex_);
        names.reserve(channels_.size());
        for (const auto &entry : channels_)
            names.push_back(entry.first);
    }
    std::sort(names.begin(), names.end());
    return names;
}

std::optional<LiveStreamEngine::Subscription>
LiveStreamEngine::subscribeTo(const std::string &channel,
                              const SubscriberOptions &options) const
{
    if (!isValidChannelName(channel))
        return std::nullopt;
    auto state = lookupChannel(channel);
    if (!state)
        return std::nullopt;
    Subscription subscription;
    subscription.channel = channel;
    subscription.priority = options.priority;
    subscription.maxPendingBytes = options.maxPendingBytes != 0
                                       ? options.maxPendingBytes
                                       : state->options.perSubscriberCapBytes;
    const uint64_t latest = state->ring.latestSequence();
    if (options.startAtLiveEdge)
    {
        subscription.cursor.nextSequence = latest + 1;
    }
    else if (options.startAtKeyFrame)
    {
        const uint64_t oldest = state->ring.oldestSequence();
        uint64_t found = latest + 1;
        for (uint64_t seq = oldest; seq <= latest; ++seq)
        {
            auto segment = state->ring.readAt(seq);
            if (segment && segment->startsWithKeyFrame)
            {
                found = seq;
                break;
            }
        }
        subscription.cursor.nextSequence = found;
    }
    else
    {
        subscription.cursor.nextSequence = state->ring.oldestSequence();
    }
    return subscription;
}

LiveStreamEngine::Subscription LiveStreamEngine::subscribe(
    bool startAtLiveEdge) const
{
    SubscriberOptions options;
    options.startAtLiveEdge = startAtLiveEdge;
    options.startAtKeyFrame = false;
    options.maxPendingBytes = 0;
    auto subscription = subscribeTo(defaultChannelName_, options);
    if (subscription)
        return *subscription;
    Subscription fallback;
    fallback.channel = defaultChannelName_;
    fallback.cursor.nextSequence = 1;
    return fallback;
}

void LiveStreamEngine::applySubscriberCap(
    const ChannelState &state,
    Subscription &subscription) const
{
    const uint64_t latest = state.ring.latestSequence();
    const uint64_t cursor = subscription.cursor.nextSequence;
    if (cursor > latest)
        return;
    const uint64_t oldest = state.ring.oldestSequence();
    if (cursor < oldest)
    {
        const uint64_t skipped = oldest - cursor;
        subscription.droppedSegments += skipped;
        subscription.cursor.dropped += skipped;
        subscription.cursor.nextSequence = oldest;
        state.droppedSubscriberSegments.fetch_add(
            skipped, std::memory_order_relaxed);
        if (oldest > latest)
            return;
    }
    if (subscription.maxPendingBytes == 0)
        return;
    const uint64_t effectiveCursor = subscription.cursor.nextSequence;
    const std::size_t totalBytes =
        subscriptionPendingBytes(state, subscription);
    if (totalBytes <= subscription.maxPendingBytes)
        return;

    std::size_t remainingBytes = totalBytes;
    uint64_t resync = latest + 1;
    for (uint64_t seq = effectiveCursor; seq <= latest; ++seq)
    {
        auto segment = state.ring.readAt(seq);
        if (segment && segment->startsWithKeyFrame &&
            remainingBytes <= subscription.maxPendingBytes)
        {
            resync = seq;
            break;
        }
        if (segment && segment->data)
            remainingBytes -= segment->data->size();
    }
    if (resync > effectiveCursor)
    {
        const uint64_t skipped = resync - effectiveCursor;
        subscription.droppedSegments += skipped;
        subscription.cursor.nextSequence = resync;
        state.droppedSubscriberSegments.fetch_add(
            skipped, std::memory_order_relaxed);
    }
}

std::size_t LiveStreamEngine::subscriptionPendingBytes(
    const ChannelState &state,
    const Subscription &subscription) const
{
    const uint64_t latest = state.ring.latestSequence();
    const uint64_t from = subscription.cursor.nextSequence;
    if (from > latest)
    {
        subscription.capScanFrom = from;
        subscription.capScanSeq = from > 0 ? from - 1 : 0;
        subscription.capScanBytes = 0;
        return 0;
    }
    auto segmentBytes = [&state](uint64_t seq) -> std::size_t {
        auto segment = state.ring.readAt(seq);
        return (segment && segment->data) ? segment->data->size() : 0;
    };
    const bool cacheUsable = subscription.capScanFrom != 0 &&
                             subscription.capScanFrom <= from &&
                             subscription.capScanSeq >=
                                 subscription.capScanFrom &&
                             from <= subscription.capScanSeq + 1;
    if (!cacheUsable)
    {
        subscription.capScanFrom = from;
        subscription.capScanSeq = from > 0 ? from - 1 : 0;
        subscription.capScanBytes = 0;
    }
    else if (subscription.capScanFrom < from)
    {
        bool reset = false;
        for (uint64_t seq = subscription.capScanFrom; seq < from; ++seq)
        {
            auto segment = state.ring.readAt(seq);
            if (!segment)
            {
                reset = true;
                break;
            }
            const std::size_t bytes =
                segment->data ? segment->data->size() : 0;
            subscription.capScanBytes =
                bytes >= subscription.capScanBytes
                    ? 0
                    : subscription.capScanBytes - bytes;
        }
        if (reset)
        {
            subscription.capScanFrom = from;
            subscription.capScanSeq = from > 0 ? from - 1 : 0;
            subscription.capScanBytes = 0;
        }
        else
        {
            subscription.capScanFrom = from;
        }
    }
    for (uint64_t seq = subscription.capScanSeq + 1; seq <= latest; ++seq)
    {
        subscription.capScanBytes += segmentBytes(seq);
    }
    if (latest > subscription.capScanSeq)
        subscription.capScanSeq = latest;
    return subscription.capScanBytes;
}

std::optional<LiveSegment> LiveStreamEngine::peekNext(
    Subscription &subscription) const
{
    const std::string channelName = subscription.channel.empty()
                                        ? defaultChannelName_
                                        : subscription.channel;
    auto state = lookupChannel(channelName);
    if (!state)
        return std::nullopt;
    applySubscriberCap(*state, subscription);
    auto segment = state->ring.readAt(subscription.cursor.nextSequence);
    if (!segment)
        return std::nullopt;
    return *segment;
}

void LiveStreamEngine::commitDelivered(Subscription &subscription,
                                       uint64_t sequence) const
{
    if (subscription.cursor.nextSequence == sequence)
    {
        subscription.cursor.nextSequence = sequence + 1;
        subscription.lastDeliveredSequence = sequence;
    }
}

std::optional<LiveSegment> LiveStreamEngine::next(
    Subscription &subscription) const
{
    auto segment = peekNext(subscription);
    if (!segment)
        return std::nullopt;
    commitDelivered(subscription, segment->sequence);
    return segment;
}

std::size_t LiveStreamEngine::pendingBytes(
    const Subscription &subscription) const
{
    const std::string channelName = subscription.channel.empty()
                                        ? defaultChannelName_
                                        : subscription.channel;
    auto state = lookupChannel(channelName);
    if (!state)
        return 0;
    return subscriptionPendingBytes(*state, subscription);
}

std::optional<LiveSegment> LiveStreamEngine::segmentAt(
    const std::string &channel,
    uint64_t sequence) const
{
    auto state = lookupChannel(channel);
    if (!state)
        return std::nullopt;
    auto segment = state->ring.readAt(sequence);
    if (!segment)
        return std::nullopt;
    return *segment;
}

std::vector<LiveSegment> LiveStreamEngine::snapshotOf(
    const std::shared_ptr<ChannelState> &state) const
{
    std::vector<LiveSegment> out;
    if (!state)
        return out;
    const uint64_t latest = state->ring.latestSequence();
    const uint64_t oldest = state->ring.oldestSequence();
    if (latest == 0)
        return out;
    out.reserve(static_cast<std::size_t>(latest - oldest + 1));
    for (uint64_t seq = oldest; seq <= latest; ++seq)
    {
        auto segment = state->ring.readAt(seq);
        if (segment)
            out.push_back(*segment);
    }
    return out;
}

std::vector<LiveSegment> LiveStreamEngine::snapshotSegments(
    const std::string &channel) const
{
    return snapshotOf(lookupChannel(channel));
}

std::vector<LiveSegment> LiveStreamEngine::snapshotSegments() const
{
    return snapshotSegments(defaultChannelName_);
}

std::string LiveStreamEngine::renderPlaylist(
    const std::string &channel) const
{
    auto state = lookupChannel(channel);
    const std::vector<LiveSegment> segments = snapshotOf(state);
    bool ended = false;
    if (state)
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        ended = state->ended;
    }

    const uint64_t fallbackDurationUs = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            segmentDuration_)
            .count());
    uint64_t maxDurationUs = 0;
    std::vector<uint64_t> durations;
    durations.reserve(segments.size());
    for (std::size_t i = 0; i < segments.size(); ++i)
    {
        uint64_t durationUs = segments[i].durationUs;
        if (i + 1 < segments.size() &&
            segments[i + 1].startPtsUs > segments[i].startPtsUs)
        {
            durationUs = segments[i + 1].startPtsUs - segments[i].startPtsUs;
        }
        if (durationUs == 0)
            durationUs = fallbackDurationUs != 0 ? fallbackDurationUs
                                                  : 1000000ull;
        durations.push_back(durationUs);
        if (durationUs > maxDurationUs)
            maxDurationUs = durationUs;
    }

    std::string out = "#EXTM3U\n#EXT-X-VERSION:3\n";
    char buf[160];
    uint64_t targetSeconds = (maxDurationUs + 999999ull) / 1000000ull;
    if (targetSeconds == 0)
        targetSeconds = 1;
    std::snprintf(buf,
                  sizeof(buf),
                  "#EXT-X-TARGETDURATION:%llu\n",
                  static_cast<unsigned long long>(targetSeconds));
    out.append(buf);
    const uint64_t mediaSequence = segments.empty()
                                       ? (state ? state->ring.oldestSequence()
                                                : 1)
                                       : segments.front().sequence;
    std::snprintf(buf,
                  sizeof(buf),
                  "#EXT-X-MEDIA-SEQUENCE:%llu\n",
                  static_cast<unsigned long long>(mediaSequence));
    out.append(buf);
    for (std::size_t i = 0; i < segments.size(); ++i)
    {
        if (segments[i].discontinuityBefore)
            out.append("#EXT-X-DISCONTINUITY\n");
        std::snprintf(buf,
                      sizeof(buf),
                      "#EXTINF:%.3f,\nseg-%llu.bin\n",
                      static_cast<double>(durations[i]) / 1e6,
                      static_cast<unsigned long long>(
                          segments[i].sequence));
        out.append(buf);
    }
    if (ended)
        out.append("#EXT-X-ENDLIST\n");
    return out;
}

std::string LiveStreamEngine::renderPlaylist() const
{
    return renderPlaylist(defaultChannelName_);
}

std::size_t LiveStreamEngine::segmentCount(
    const std::string &channel) const
{
    auto state = lookupChannel(channel);
    if (!state)
        return 0;
    const uint64_t latest = state->ring.latestSequence();
    if (latest == 0)
        return 0;
    return static_cast<std::size_t>(latest -
                                   state->ring.oldestSequence() + 1);
}

std::size_t LiveStreamEngine::segmentCount() const
{
    return segmentCount(defaultChannelName_);
}

uint64_t LiveStreamEngine::latestSequence(
    const std::string &channel) const
{
    auto state = lookupChannel(channel);
    return state ? state->ring.latestSequence() : 0;
}

uint64_t LiveStreamEngine::latestSequence() const
{
    return latestSequence(defaultChannelName_);
}

uint64_t LiveStreamEngine::oldestSequence(
    const std::string &channel) const
{
    auto state = lookupChannel(channel);
    return state ? state->ring.oldestSequence() : 1;
}

std::optional<ChannelStats> LiveStreamEngine::channelStats(
    const std::string &name) const
{
    auto state = lookupChannel(name);
    if (!state)
        return std::nullopt;
    ChannelStats stats;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        stats.pendingSegmentBytes = state->pending.size();
        stats.sourceEpoch = state->sourceEpoch;
        stats.ended = state->ended;
    }
    stats.publishedFrames =
        state->publishedFrames.load(std::memory_order_relaxed);
    stats.publishedSegments =
        state->publishedSegments.load(std::memory_order_relaxed);
    stats.nonMonotonicFrames =
        state->nonMonotonicFrames.load(std::memory_order_relaxed);
    stats.droppedSubscriberSegments =
        state->droppedSubscriberSegments.load(std::memory_order_relaxed);
    stats.latestSequence = state->ring.latestSequence();
    stats.oldestSequence = state->ring.oldestSequence();
    return stats;
}

ChannelStats LiveStreamEngine::stats() const
{
    auto result = channelStats(defaultChannelName_);
    return result ? *result : ChannelStats{};
}

}
}
