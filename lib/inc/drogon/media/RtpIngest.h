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

// Ingest source for RTP media (RFC 3550) with H.264 RTP payload
// reassembly (RFC 6184). This is the media-layer receiver of a WebRTC
// pipeline: datagrams arrive as plaintext RTP (e.g. from a local gateway
// that already terminated DTLS/SRTP, or from an RTP sender on the
// network), are reordered through a bounded jitter buffer, reassembled
// into Annex-B access units and published to the FrameSink (typically an
// EngineFrameSink feeding a LiveStreamEngine channel).
//
// Scope of this version: RTP plus minimal RTCP accounting, a single
// tracked SSRC (optionally filtered) and the H.264/AVC RTP payload
// (single NAL, STAP-A and FU-A). DTLS, SRTP and ICE signaling are NOT
// implemented yet; see rtpIngestAdapterDescriptor() for the exact gap.
//
// Threading: feedDatagram() may be called from any thread; all mutable
// stream state is guarded by an internal mutex and the counters are
// atomic.
//
// Memory discipline: the jitter buffer is a fixed power-of-two slot
// array (default 64 packets), the access-unit buffer is capped (default
// 4 MiB) and FU-A fragments are capped (1 MiB). Oversized access units
// are dropped and counted instead of growing without bound, and slot
// strings are recycled through swap() so the buffer stops growing after
// the first steady-state packets.
class RtpIngestSource : public IngestSource
{
  public:
    explicit RtpIngestSource(std::shared_ptr<FrameSink> sink);

    // Feed one received UDP datagram (an RTP packet or an RTCP compound
    // packet). Returns false for malformed datagrams or when stopped.
    bool feedDatagram(std::string_view data);

    // IngestSource interface: the frame payload carries the raw datagram
    // bytes (same convention as TsOverUdpSource).
    bool pushFrame(const IngestFrame &frame) override;

    std::string name() const override
    {
        return "rtp";
    }

    RtpSourceStats stats() const;

    // Bounded jitter buffer; rounded up to a power of two and clamped to
    // [1, 4096]. Changing it resets the stream state.
    void setJitterSlots(std::size_t slots);
    std::size_t jitterSlots() const;

    // Access-unit buffer cap in bytes, clamped to [64 KiB, 64 MiB].
    void setFrameCapBytes(std::size_t bytes);
    std::size_t frameCapBytes() const;

    // RTP clock rate in Hz used for pts conversion (default 90000 for
    // video; audio streams typically use 48000).
    void setClockRateHz(uint32_t rateHz);
    uint32_t clockRateHz() const;

    // When non-zero, datagrams from other SSRCs are ignored.
    void setAllowedSsrc(uint32_t ssrc);
    uint32_t allowedSsrc() const;

    // The SSRC currently tracked (0 before the first packet).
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

    // Stream state, guarded by mutex_.
    std::vector<JitterSlot> slots_;
    std::size_t slotMask_{63};
    bool haveNextSeq_{false};
    uint16_t nextSeq16_{0};
    bool haveSsrc_{false};
    uint32_t currentSsrc_{0};

    // Access-unit assembly state, guarded by mutex_.
    std::string frameBuf_;
    uint32_t framePts_{0};
    bool frameHasPts_{false};
    bool frameHasKey_{false};
    uint64_t lastEmittedPtsUs_{0};
    bool haveLastPts_{false};

    // FU-A fragmentation state, guarded by mutex_.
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

// Documents what the in-tree RTP ingest covers and what secure WebRTC
// still lacks (DTLS, SRTP, ICE).
DROGON_EXPORT AdapterDescriptor rtpIngestAdapterDescriptor();

}  // namespace media
}  // namespace drogon