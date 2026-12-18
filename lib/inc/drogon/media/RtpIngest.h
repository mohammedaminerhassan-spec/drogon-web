#pragma once

#include <drogon/media/MediaIngest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace drogon
{
namespace media
{

struct RtpSourceStats
{
    uint64_t datagrams{0};
    uint64_t rtpPackets{0};
    uint64_t rtcpPackets{0};
    uint64_t lostPackets{0};
    uint64_t duplicatePackets{0};
    uint64_t latePackets{0};
    uint64_t malformedPackets{0};
    uint64_t ignoredSsrcPackets{0};
    uint64_t ssrcChanges{0};
    uint64_t emittedFrames{0};
    uint64_t keyFramesEmitted{0};
    uint64_t frameOverflowDrops{0};
    uint64_t fragmentationDrops{0};
};

class RtpIngestSource : public IngestSource
{
  public:
    explicit RtpIngestSource(std::shared_ptr<FrameSink> sink);

    bool feedDatagram(std::string_view data);

    bool pushFrame(const IngestFrame &frame) override;

    std::string name() const override
    {
        return "rtp";
    }

    RtpSourceStats stats() const;

    void setJitterSlots(std::size_t slots);
    std::size_t jitterSlots() const;

    void setFrameCapBytes(std::size_t bytes);
    std::size_t frameCapBytes() const;

    void setClockRateHz(uint32_t rateHz);
    uint32_t clockRateHz() const;

    void setAllowedSsrc(uint32_t ssrc);
    uint32_t allowedSsrc() const;

    uint32_t currentSsrc() const;

  private:
    struct JitterSlot
    {
        bool used{false};
        uint32_t timestamp{0};
        bool marker{false};
        std::string payload;
    };

    void feedRtpLocked(uint16_t sequence,
                       uint32_t timestamp,
                       bool marker,
                       std::string_view payload);
    void handleRtcpCompound(std::string_view data);
    void placeSlotLocked(std::size_t index,
                         uint32_t timestamp,
                         bool marker,
                         std::string_view payload);
    void drainLocked();
    void appendH264Locked(std::string_view payload,
                          bool marker,
                          uint32_t timestamp);
    void appendNalLocked(std::string_view nal, uint32_t timestamp);
    void emitFrameLocked();
    void resetStreamStateLocked();
    uint64_t timestampToUs(uint32_t timestamp) const;

    std::shared_ptr<FrameSink> sink_;
    mutable std::mutex mutex_;

    std::atomic<std::size_t> jitterSlots_{64};
    std::atomic<std::size_t> frameCapBytes_{4ull << 20};
    std::atomic<uint32_t> clockRateHz_{90000};
    std::atomic<uint32_t> allowedSsrc_{0};

    std::vector<JitterSlot> slots_;
    std::size_t slotMask_{63};
    bool haveNextSeq_{false};
    uint16_t nextSeq16_{0};
    bool haveSsrc_{false};
    uint32_t currentSsrc_{0};

    std::string frameBuf_;
    uint32_t framePts_{0};
    bool frameHasPts_{false};
    bool frameHasKey_{false};
    uint64_t lastEmittedPtsUs_{0};
    bool haveLastPts_{false};

    std::string fuBuf_;
    uint8_t fuHeader_{0};
    bool fuActive_{false};

    std::atomic<uint64_t> datagrams_{0};
    std::atomic<uint64_t> rtpPackets_{0};
    std::atomic<uint64_t> rtcpPackets_{0};
    std::atomic<uint64_t> lostPackets_{0};
    std::atomic<uint64_t> duplicatePackets_{0};
    std::atomic<uint64_t> latePackets_{0};
    std::atomic<uint64_t> malformedPackets_{0};
    std::atomic<uint64_t> ignoredSsrcPackets_{0};
    std::atomic<uint64_t> ssrcChanges_{0};
    std::atomic<uint64_t> emittedFrames_{0};
    std::atomic<uint64_t> keyFramesEmitted_{0};
    std::atomic<uint64_t> frameOverflowDrops_{0};
    std::atomic<uint64_t> fragmentationDrops_{0};
};

DROGON_EXPORT AdapterDescriptor rtpIngestAdapterDescriptor();

}
}