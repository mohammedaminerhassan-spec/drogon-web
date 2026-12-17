#include <drogon/media/RtpIngest.h>

#include <utility>

namespace drogon
{
namespace media
{
namespace
{
constexpr std::size_t kMaxFuBytes = 1ull << 20;
constexpr std::size_t kMinFrameCapBytes = 64ull << 10;
constexpr std::size_t kMaxFrameCapBytes = 64ull << 20;
constexpr std::size_t kMinJitterSlots = 1;
constexpr std::size_t kMaxJitterSlots = 4096;

uint16_t be16(std::string_view data, std::size_t offset)
{
    return static_cast<uint16_t>(
        (static_cast<uint16_t>(static_cast<uint8_t>(data[offset])) << 8) |
        static_cast<uint8_t>(data[offset + 1]));
}

uint32_t be32(std::string_view data, std::size_t offset)
{
    return (static_cast<uint32_t>(static_cast<uint8_t>(data[offset])) << 24) |
           (static_cast<uint32_t>(static_cast<uint8_t>(data[offset + 1]))
            << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(data[offset + 2]))
            << 8) |
           static_cast<uint32_t>(static_cast<uint8_t>(data[offset + 3]));
}

// Payload types 72-76 are reserved for RTCP when multiplexed with RTP
// (RFC 5761) and 200-206 are the native RTCP types.
bool isRtcpPayloadType(uint8_t payloadType)
{
    return (payloadType >= 72 && payloadType <= 76) ||
           (payloadType >= 200 && payloadType <= 206);
}
}  // namespace

RtpIngestSource::RtpIngestSource(std::shared_ptr<FrameSink> sink)
    : sink_(std::move(sink))
{
    slots_.assign(64, JitterSlot{});
    slotMask_ = 63;
}

bool RtpIngestSource::feedDatagram(std::string_view data)
{
    if (!running())
    {
        return false;
    }
    datagrams_.fetch_add(1, std::memory_order_relaxed);
    if (data.size() < 12)
    {
        malformedPackets_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const uint8_t b0 = static_cast<uint8_t>(data[0]);
    const uint8_t b1 = static_cast<uint8_t>(data[1]);
    const uint8_t version = static_cast<uint8_t>(b0 >> 6);
    const bool padding = (b0 >> 5) & 1;
    const bool extension = (b0 >> 4) & 1;
    const uint8_t csrcCount = static_cast<uint8_t>(b0 & 0x0F);
    const uint8_t payloadType = static_cast<uint8_t>(b1 & 0x7F);
    const bool marker = (b1 >> 7) & 1;
    if (version != 2)
    {
        malformedPackets_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (isRtcpPayloadType(payloadType))
    {
        handleRtcpCompound(data);
        return true;
    }
    std::size_t offset = 12 + 4ull * csrcCount;
    if (offset > data.size())
    {
        malformedPackets_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (extension)
    {
        if (data.size() - offset < 4)
        {
            malformedPackets_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        const uint16_t extWords = be16(data, offset + 2);
        const std::size_t extBytes = 4ull * extWords;
        if (data.size() - offset - 4 < extBytes)
        {
            malformedPackets_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        offset += 4 + extBytes;
    }
    std::size_t payloadEnd = data.size();
    if (padding)
    {
        const uint8_t padCount =
            static_cast<uint8_t>(data[data.size() - 1]);
        if (padCount == 0 ||
            static_cast<std::size_t>(padCount) > data.size() - offset)
        {
            malformedPackets_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        payloadEnd = data.size() - padCount;
    }
    if (payloadEnd < offset)
    {
        malformedPackets_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const uint16_t sequence = be16(data, 2);
    const uint32_t timestamp = be32(data, 4);
    const uint32_t ssrc = be32(data, 8);
    rtpPackets_.fetch_add(1, std::memory_order_relaxed);
    const uint32_t filter = allowedSsrc_.load(std::memory_order_relaxed);
    if (filter != 0 && ssrc != filter)
    {
        ignoredSsrcPackets_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!haveSsrc_)
    {
        haveSsrc_ = true;
        currentSsrc_ = ssrc;
    }
    else if (ssrc != currentSsrc_)
    {
        ssrcChanges_.fetch_add(1, std::memory_order_relaxed);
        resetStreamStateLocked();
        currentSsrc_ = ssrc;
    }
    feedRtpLocked(
        sequence, timestamp, marker, data.substr(offset, payloadEnd - offset));
    return true;
}

bool RtpIngestSource::pushFrame(const IngestFrame &frame)
{
    if (!frame.payload)
    {
        return false;
    }
    return feedDatagram(std::string_view{*frame.payload});
}

RtpSourceStats RtpIngestSource::stats() const
{
    RtpSourceStats out;
    out.datagrams = datagrams_.load(std::memory_order_relaxed);
    out.rtpPackets = rtpPackets_.load(std::memory_order_relaxed);
    out.rtcpPackets = rtcpPackets_.load(std::memory_order_relaxed);
    out.lostPackets = lostPackets_.load(std::memory_order_relaxed);
    out.duplicatePackets = duplicatePackets_.load(std::memory_order_relaxed);
    out.latePackets = latePackets_.load(std::memory_order_relaxed);
    out.malformedPackets = malformedPackets_.load(std::memory_order_relaxed);
    out.ignoredSsrcPackets =
        ignoredSsrcPackets_.load(std::memory_order_relaxed);
    out.ssrcChanges = ssrcChanges_.load(std::memory_order_relaxed);
    out.emittedFrames = emittedFrames_.load(std::memory_order_relaxed);
    out.keyFramesEmitted = keyFramesEmitted_.load(std::memory_order_relaxed);
    out.frameOverflowDrops =
        frameOverflowDrops_.load(std::memory_order_relaxed);
    out.fragmentationDrops =
        fragmentationDrops_.load(std::memory_order_relaxed);
    return out;
}

void RtpIngestSource::setJitterSlots(std::size_t slots)
{
    std::size_t clamped = slots;
    if (clamped < kMinJitterSlots)
    {
        clamped = kMinJitterSlots;
    }
    if (clamped > kMaxJitterSlots)
    {
        clamped = kMaxJitterSlots;
    }
    std::size_t power = 1;
    while (power < clamped)
    {
        power <<= 1;
    }
    jitterSlots_.store(power, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(mutex_);
    slots_.assign(power, JitterSlot{});
    slotMask_ = power - 1;
    resetStreamStateLocked();
}

std::size_t RtpIngestSource::jitterSlots() const
{
    return jitterSlots_.load(std::memory_order_relaxed);
}

void RtpIngestSource::setFrameCapBytes(std::size_t bytes)
{
    std::size_t clamped = bytes;
    if (clamped < kMinFrameCapBytes)
    {
        clamped = kMinFrameCapBytes;
    }
    if (clamped > kMaxFrameCapBytes)
    {
        clamped = kMaxFrameCapBytes;
    }
    frameCapBytes_.store(clamped, std::memory_order_relaxed);
}

std::size_t RtpIngestSource::frameCapBytes() const
{
    return frameCapBytes_.load(std::memory_order_relaxed);
}

void RtpIngestSource::setClockRateHz(uint32_t rateHz)
{
    if (rateHz == 0)
    {
        return;  // keep the current rate
    }
    clockRateHz_.store(rateHz, std::memory_order_relaxed);
}

uint32_t RtpIngestSource::clockRateHz() const
{
    return clockRateHz_.load(std::memory_order_relaxed);
}

void RtpIngestSource::setAllowedSsrc(uint32_t ssrc)
{
    allowedSsrc_.store(ssrc, std::memory_order_relaxed);
}

uint32_t RtpIngestSource::allowedSsrc() const
{
    return allowedSsrc_.load(std::memory_order_relaxed);
}

uint32_t RtpIngestSource::currentSsrc() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return currentSsrc_;
}

void RtpIngestSource::handleRtcpCompound(std::string_view data)
{
    std::size_t offset = 0;
    while (offset + 4 <= data.size())
    {
        const std::size_t lengthWords =
            static_cast<std::size_t>(be16(data, offset + 2)) + 1;
        const std::size_t packetBytes = lengthWords * 4;
        if (offset + packetBytes > data.size())
        {
            malformedPackets_.fetch_add(1, std::memory_order_relaxed);
            break;
        }
        rtcpPackets_.fetch_add(1, std::memory_order_relaxed);
        offset += packetBytes;
    }
}

void RtpIngestSource::feedRtpLocked(uint16_t sequence,
                                    uint32_t timestamp,
                                    bool marker,
                                    std::string_view payload)
{
    const std::size_t index = sequence & slotMask_;
    if (!haveNextSeq_)
    {
        nextSeq16_ = sequence;
        haveNextSeq_ = true;
        placeSlotLocked(index, timestamp, marker, payload);
        drainLocked();
        return;
    }
    const int16_t distance = static_cast<int16_t>(
        static_cast<uint16_t>(sequence) - static_cast<uint16_t>(nextSeq16_));
    if (distance == 0)
    {
        placeSlotLocked(index, timestamp, marker, payload);
        nextSeq16_ = static_cast<uint16_t>(nextSeq16_ + 1);
        drainLocked();
        return;
    }
    if (distance > 0)
    {
        lostPackets_.fetch_add(static_cast<uint64_t>(distance),
                               std::memory_order_relaxed);
        nextSeq16_ = static_cast<uint16_t>(nextSeq16_ + distance);
        if (static_cast<std::size_t>(distance) >=
            jitterSlots_.load(std::memory_order_relaxed))
        {
            // The packet is further ahead than the whole reorder window;
            // buffering it could never complete in time.
            latePackets_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        placeSlotLocked(index, timestamp, marker, payload);
        drainLocked();
        return;
    }
    // distance < 0: this sequence number is already behind the window.
    if (slots_[index].used)
    {
        duplicatePackets_.fetch_add(1, std::memory_order_relaxed);
    }
    else
    {
        latePackets_.fetch_add(1, std::memory_order_relaxed);
    }
}

void RtpIngestSource::placeSlotLocked(std::size_t index,
                                      uint32_t timestamp,
                                      bool marker,
                                      std::string_view payload)
{
    JitterSlot &slot = slots_[index];
    slot.used = true;
    slot.timestamp = timestamp;
    slot.marker = marker;
    slot.payload.assign(payload.data(), payload.size());
}

void RtpIngestSource::drainLocked()
{
    while (haveNextSeq_)
    {
        const std::size_t index = nextSeq16_ & slotMask_;
        JitterSlot &slot = slots_[index];
        if (!slot.used)
        {
            break;
        }
        const uint32_t timestamp = slot.timestamp;
        const bool marker = slot.marker;
        std::string payload;
        payload.swap(slot.payload);
        slot.used = false;
        slot.timestamp = 0;
        slot.marker = false;
        nextSeq16_ = static_cast<uint16_t>(nextSeq16_ + 1);
        appendH264Locked(std::string_view(payload), marker, timestamp);
    }
}

void RtpIngestSource::appendH264Locked(std::string_view payload,
                                       bool marker,
                                       uint32_t timestamp)
{
    if (payload.empty())
    {
        if (marker)
        {
            if (fuActive_)
            {
                fuActive_ = false;
                fuBuf_.clear();
                fragmentationDrops_.fetch_add(1, std::memory_order_relaxed);
            }
            if (frameHasPts_)
            {
                emitFrameLocked();
            }
        }
        return;
    }
    const uint8_t first = static_cast<uint8_t>(payload[0]);
    const uint8_t nalType = first & 0x1F;
    if (nalType >= 1 && nalType <= 23)
    {
        // Single NAL unit packet (RFC 6184, section 5.6).
        appendNalLocked(payload, timestamp);
    }
    else if (nalType == 24)
    {
        // STAP-A: one packet carries several complete NAL units.
        std::size_t offset = 1;
        while (offset + 2 <= payload.size())
        {
            const uint16_t nalSize = be16(payload, offset);
            offset += 2;
            if (nalSize == 0 || offset + nalSize > payload.size())
            {
                fragmentationDrops_.fetch_add(1, std::memory_order_relaxed);
                break;
            }
            appendNalLocked(payload.substr(offset, nalSize), timestamp);
            offset += nalSize;
        }
    }
    else if (nalType == 28)
    {
        // FU-A: fragmented NAL unit (RFC 6184, section 5.8).
        if (payload.size() < 2)
        {
            fragmentationDrops_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        const uint8_t fuHeader = static_cast<uint8_t>(payload[1]);
        const bool start = (fuHeader >> 7) & 1;
        const bool end = (fuHeader >> 6) & 1;
        const std::string_view fragments(payload.data() + 2,
                                         payload.size() - 2);
        if (start)
        {
            fuActive_ = true;
            fuBuf_.clear();
            fuHeader_ =
                static_cast<uint8_t>((first & 0xE0) | (fuHeader & 0x1F));
        }
        else if (!fuActive_)
        {
            fragmentationDrops_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (fuBuf_.size() + fragments.size() > kMaxFuBytes)
        {
            fuActive_ = false;
            fuBuf_.clear();
            fragmentationDrops_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        fuBuf_.append(fragments.data(), fragments.size());
        if (end)
        {
            std::string nal;
            nal.reserve(fuBuf_.size() + 1);
            nal.push_back(static_cast<char>(fuHeader_));
            nal.append(fuBuf_);
            fuBuf_.clear();
            fuActive_ = false;
            appendNalLocked(nal, timestamp);
        }
    }
    else
    {
        // Reserved / unsupported NAL types (25-27, 29-31).
        malformedPackets_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (marker)
    {
        if (fuActive_)
        {
            fuActive_ = false;
            fuBuf_.clear();
            fragmentationDrops_.fetch_add(1, std::memory_order_relaxed);
        }
        if (frameHasPts_)
        {
            emitFrameLocked();
        }
    }
}

void RtpIngestSource::appendNalLocked(std::string_view nal,
                                      uint32_t timestamp)
{
    if (nal.empty())
    {
        return;
    }
    const std::size_t cap =
        frameCapBytes_.load(std::memory_order_relaxed);
    if (frameBuf_.size() + 4 + nal.size() > cap)
    {
        // The access unit exceeds the cap: drop it instead of growing
        // without bound; the next marker/overflow starts a fresh unit.
        frameOverflowDrops_.fetch_add(1, std::memory_order_relaxed);
        frameBuf_.clear();
        frameHasPts_ = false;
        frameHasKey_ = false;
        return;
    }
    if (!frameHasPts_)
    {
        framePts_ = timestamp;
        frameHasPts_ = true;
    }
    frameBuf_.append("\x00\x00\x00\x01", 4);
    frameBuf_.append(nal.data(), nal.size());
    const uint8_t nalType = static_cast<uint8_t>(nal[0]) & 0x1F;
    if (nalType == 5 || nalType == 7)
    {
        frameHasKey_ = true;  // IDR or SPS
    }
}

void RtpIngestSource::emitFrameLocked()
{
    if (!frameHasPts_ || frameBuf_.empty())
    {
        frameBuf_.clear();
        frameHasPts_ = false;
        frameHasKey_ = false;
        return;
    }
    const uint64_t ptsUs = timestampToUs(framePts_);
    IngestFrame frame;
    frame.ptsUs = ptsUs;
    if (haveLastPts_ && ptsUs > lastEmittedPtsUs_)
    {
        frame.durationUs = ptsUs - lastEmittedPtsUs_;
    }
    frame.keyFrame = frameHasKey_;
    frame.sourceId = "rtp";
    frame.payload =
        std::make_shared<const std::string>(std::move(frameBuf_));
    frameBuf_.clear();
    frameHasPts_ = false;
    frameHasKey_ = false;
    lastEmittedPtsUs_ = ptsUs;
    haveLastPts_ = true;
    emittedFrames_.fetch_add(1, std::memory_order_relaxed);
    if (frame.keyFrame)
    {
        keyFramesEmitted_.fetch_add(1, std::memory_order_relaxed);
    }
    // The sink runs under mutex_: engine publishes are internally locked
    // and never re-enter this source, so this cannot deadlock.
    if (sink_ && running())
    {
        sink_->onFrame(frame);
    }
}

void RtpIngestSource::resetStreamStateLocked()
{
    for (JitterSlot &slot : slots_)
    {
        slot.used = false;
        slot.timestamp = 0;
        slot.marker = false;
        slot.payload.clear();
    }
    haveNextSeq_ = false;
    nextSeq16_ = 0;
    frameBuf_.clear();
    framePts_ = 0;
    frameHasPts_ = false;
    frameHasKey_ = false;
    haveLastPts_ = false;
    lastEmittedPtsUs_ = 0;
    fuBuf_.clear();
    fuHeader_ = 0;
    fuActive_ = false;
}

uint64_t RtpIngestSource::timestampToUs(uint32_t timestamp) const
{
    const uint64_t rate = clockRateHz_.load(std::memory_order_relaxed);
    if (rate == 0)
    {
        return 0;
    }
    return static_cast<uint64_t>(timestamp) * 1000000ull / rate;
}

AdapterDescriptor rtpIngestAdapterDescriptor()
{
    AdapterDescriptor descriptor;
    descriptor.protocol = "rtp";
    descriptor.stackLinked = true;
    descriptor.missing = "DTLS/SRTP/ICE signaling";
    descriptor.requiredWork =
        "Plaintext RTP ingest is implemented (RtpIngestSource: RFC 3550 "
        "reordering plus RFC 6184 H.264 reassembly). Secure WebRTC still "
        "needs the DTLS handshake, SRTP decryption (AES-128-CM plus "
        "HMAC-SHA1) and ICE/STUN connectivity before raw browser media "
        "can flow directly into this source.";
    return descriptor;
}

}  // namespace media
}  // namespace drogon