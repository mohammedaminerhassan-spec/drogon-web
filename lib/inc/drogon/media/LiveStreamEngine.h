#pragma once
#include <drogon/exports.h>
#include <drogon/media/MediaRingBuffer.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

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
    uint64_t endPtsUs{0};
    bool startsWithKeyFrame{false};
    bool discontinuityBefore{false};
    uint64_t sourceEpoch{0};
    std::string channel;
    uint64_t byteOffset{0};
    uint64_t byteLength{0};
};
struct IngestFrame
{
    uint64_t ptsUs{0};
    uint64_t dtsUs{0};
    bool hasDts{false};
    uint64_t durationUs{0};
    bool keyFrame{false};
    std::shared_ptr<const std::string> payload;
    std::string sourceId;
};
inline bool isValidChannelName(const std::string &name)
{
    if (name.empty() || name.size() > 128)
        return false;
    for (char c : name)
    {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '.' || c == '_' ||
                        c == '-';
        if (!ok)
            return false;
    }
    return true;
}

struct ChannelOptions
{
    std::size_t ringSegments{64};
    std::string contentType{"application/octet-stream"};
    std::size_t perSubscriberCapBytes{4ull << 20};
    std::size_t maxPendingSegmentBytes{16ull << 20};
};

struct EngineOptions
{
    std::size_t ringSegments{64};
    std::chrono::milliseconds segmentDuration{std::chrono::seconds(2)};
    std::size_t perSubscriberCapBytes{4ull << 20};
    std::size_t maxPendingSegmentBytes{16ull << 20};
    std::string contentType{"application/octet-stream"};
    std::string defaultChannelName{"default"};
};

struct SubscriberOptions
{
    bool startAtLiveEdge{false};
    bool startAtKeyFrame{true};
    std::size_t maxPendingBytes{0};
    int priority{2};
};

struct ChannelStats
{
    uint64_t publishedFrames{0};
    uint64_t publishedSegments{0};
    uint64_t nonMonotonicFrames{0};
    uint64_t droppedSubscriberSegments{0};
    std::size_t pendingSegmentBytes{0};
    uint64_t latestSequence{0};
    uint64_t oldestSequence{1};
    uint64_t sourceEpoch{0};
    bool ended{false};
};
class DROGON_EXPORT LiveStreamEngine
{
  public:
    using Clock = std::chrono::steady_clock;

    explicit LiveStreamEngine(
        std::size_t ringSegments = 64,
        std::chrono::milliseconds segmentDuration =
            std::chrono::seconds(2));
    explicit LiveStreamEngine(const EngineOptions &options);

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
        std::string channel;
        std::size_t maxPendingBytes{4ull << 20};
        int priority{2};
        uint64_t droppedSegments{0};
        uint64_t lastDeliveredSequence{0};
        // Incremental pending-bytes cache for applySubscriberCap:
        // capScanBytes is the summed payload size of ring segments
        // with sequence in [capScanFrom, capScanSeq]. capScanFrom==0
        // means the cache is cold. Mutable because pendingBytes()
        // takes a const Subscription& but may warm the cache.
        mutable uint64_t capScanFrom{0};
        mutable uint64_t capScanSeq{0};
        mutable std::size_t capScanBytes{0};
    };
    Subscription subscribe(bool startAtLiveEdge = false) const;
    std::optional<LiveSegment> next(Subscription &subscription) const;
    std::string renderPlaylist() const;
    std::size_t segmentCount() const;
    uint64_t latestSequence() const;
    bool registerChannel(const std::string &name,
                         const ChannelOptions &options);
    bool hasChannel(const std::string &name) const;
    bool removeChannel(const std::string &name);
    std::vector<std::string> channelNames() const;
    const std::string &defaultChannelName() const
    {
        return defaultChannelName_;
    }
    bool publishFrame(const IngestFrame &frame);
    bool publishFrameTo(const std::string &channel,
                        const IngestFrame &frame);
    uint64_t flushSegmentTo(const std::string &channel);
    void markDiscontinuity(const std::string &channel);
    void markDiscontinuity();
    uint64_t switchSource(const std::string &channel);
    uint64_t switchSource();
    void endStreamTo(const std::string &channel);
    void endStream();
    bool isEnded(const std::string &channel) const;
    bool isEnded() const;
    uint64_t sourceEpoch(const std::string &channel) const;
    std::optional<Subscription> subscribeTo(
        const std::string &channel,
        const SubscriberOptions &options) const;
    std::optional<LiveSegment> peekNext(Subscription &subscription) const;
    void commitDelivered(Subscription &subscription,
                         uint64_t sequence) const;
    std::size_t pendingBytes(const Subscription &subscription) const;
    std::optional<LiveSegment> segmentAt(const std::string &channel,
                                         uint64_t sequence) const;
    std::vector<LiveSegment> snapshotSegments(
        const std::string &channel) const;
    std::vector<LiveSegment> snapshotSegments() const;
    std::string renderPlaylist(const std::string &channel) const;
    std::size_t segmentCount(const std::string &channel) const;
    uint64_t latestSequence(const std::string &channel) const;
    uint64_t oldestSequence(const std::string &channel) const;
    std::optional<ChannelStats> channelStats(
        const std::string &name) const;
    ChannelStats stats() const;

    std::chrono::milliseconds segmentDuration() const
    {
        return segmentDuration_;
    }

  private:
    struct ChannelState
    {
        explicit ChannelState(const ChannelOptions &options);
        MediaRingBuffer<LiveSegment> ring;
        ChannelOptions options;
        mutable std::mutex mutex;
        std::string pending;
        uint64_t pendingStartPtsUs{0};
        uint64_t pendingEndPtsUs{0};
        bool pendingHasFrames{false};
        bool pendingStartsWithKeyFrame{false};
        bool discontinuityPending{false};
        bool ended{false};
        uint64_t sourceEpoch{0};
        uint64_t lastPtsUs{0};
        bool hasLastPts{false};
        std::atomic<uint64_t> nonMonotonicFrames{0};
        std::atomic<uint64_t> publishedFrames{0};
        std::atomic<uint64_t> publishedSegments{0};
        mutable std::atomic<uint64_t> droppedSubscriberSegments{0};
    };

    std::shared_ptr<ChannelState> lookupChannel(
        const std::string &name) const;
    std::shared_ptr<ChannelState> ensureChannel(
        const std::string &name,
        const ChannelOptions &options);
    ChannelOptions defaultChannelOptions() const;
    uint64_t flushPendingLocked(ChannelState &state,
                                const std::string &channelName,
                                uint64_t endHintUs,
                                bool hasEndHint);
    void applySubscriberCap(const ChannelState &state,
                            Subscription &subscription) const;
    // Reconciles subscription.capScan* to [cursor.nextSequence,
    // ring.latestSequence()] and returns the summed payload bytes in
    // that window. Amortized O(newly published + skipped) segments.
    std::size_t subscriptionPendingBytes(
        const ChannelState &state,
        const Subscription &subscription) const;
    bool publishToState(ChannelState &state,
                        const std::string &channelName,
                        const IngestFrame &frame);
    std::vector<LiveSegment> snapshotOf(
        const std::shared_ptr<ChannelState> &state) const;

    const std::chrono::milliseconds segmentDuration_;
    // Retained from EngineOptions for the segment-ring sizing contract;
    // no current reader (segment retention is driven by ChannelState).
    [[maybe_unused]] const std::size_t ringSegments_;
    const EngineOptions engineOptions_;
    std::string defaultChannelName_{"default"};
    mutable std::mutex channelsMutex_;
    std::unordered_map<std::string, std::shared_ptr<ChannelState>>
        channels_;
};

}
}
