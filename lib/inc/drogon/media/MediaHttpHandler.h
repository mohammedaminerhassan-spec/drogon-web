#pragma once
#include <drogon/HttpAppFramework.h>
#include <drogon/exports.h>
#include <drogon/media/LiveStreamEngine.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <ultrantor/net/EventLoop.h>

namespace drogon
{
namespace media
{

enum class MediaPriority : int
{
    Background = 0,
    Low = 1,
    Normal = 2,
    High = 3
};

struct MediaCongestionOptions
{
    std::size_t maxGlobalPendingBytes{256ull << 20};
    double highWatermarkRatio{0.8};
    std::size_t maxSubscribers{1024};
    std::size_t perSubscriberCapBytes{4ull << 20};
    int retryAfterSeconds{1};
    double loopLagShedThresholdMs{250.0};
};
class DROGON_EXPORT MediaCongestionController
    : public std::enable_shared_from_this<MediaCongestionController>
{
  public:
    explicit MediaCongestionController(MediaCongestionOptions options = {});

    class AdmissionToken
    {
      public:
        AdmissionToken() = default;
        ~AdmissionToken();
        AdmissionToken(const AdmissionToken &) = delete;
        AdmissionToken &operator=(const AdmissionToken &) = delete;
        AdmissionToken(AdmissionToken &&other) noexcept;
        AdmissionToken &operator=(AdmissionToken &&other) noexcept;
        bool admitted() const
        {
            return active_;
        }
        MediaPriority priority() const
        {
            return priority_;
        }
        std::size_t reservedBytes() const
        {
            return reservedBytes_;
        }
        void release();

      private:
        friend class MediaCongestionController;
        // Shared ownership: releasing a token can never dereference
        // a destroyed controller.
        std::shared_ptr<MediaCongestionController> controller_;
        MediaPriority priority_{MediaPriority::Normal};
        std::size_t reservedBytes_{0};
        bool active_{false};
    };

    AdmissionToken tryAdmit(MediaPriority priority);
    AdmissionToken tryAdmit(MediaPriority priority,
                            std::size_t reserveBytes);
    bool shouldShed(MediaPriority priority) const;
    void addPendingBytes(std::size_t bytes);
    void removePendingBytes(std::size_t bytes);

    std::size_t pendingBytes() const
    {
        return pending_.value.load(std::memory_order_acquire);
    }
    std::size_t activeSubscribers() const
    {
        return activeSubscribers_.value.load(std::memory_order_acquire);
    }
    std::size_t activeSubscribers(MediaPriority priority) const
    {
        return activeByPriority_[priorityIndex(priority)]
            .value.load(std::memory_order_acquire);
    }
    uint64_t admittedCount() const
    {
        return admitted_.value.load(std::memory_order_acquire);
    }
    uint64_t rejectedCount() const
    {
        return rejected_.value.load(std::memory_order_acquire);
    }
    uint64_t rejectedCount(MediaPriority priority) const
    {
        return rejectedByPriority_[priorityIndex(priority)]
            .value.load(std::memory_order_acquire);
    }
    std::size_t highWatermarkBytes() const
    {
        return highWatermarkBytes_;
    }
    std::size_t maxGlobalPendingBytes() const
    {
        return options_.maxGlobalPendingBytes;
    }
    int retryAfterSeconds() const
    {
        return options_.retryAfterSeconds;
    }
    double loopLagEstimateMs() const
    {
        return loopLagMs_.load(std::memory_order_acquire);
    }
    void setLoopLagEstimateMs(double milliseconds)
    {
        loopLagMs_.store(milliseconds, std::memory_order_release);
    }
    void startLoopLagProbe(ultrantor::EventLoop *loop,
                           double intervalSeconds = 1.0);
    void stopLoopLagProbe(ultrantor::EventLoop *loop);
    const MediaCongestionOptions &options() const
    {
        return options_;
    }

    static std::size_t priorityIndex(MediaPriority priority)
    {
        const int index = static_cast<int>(priority);
        if (index < 0)
            return 0;
        if (index > 3)
            return 3;
        return static_cast<std::size_t>(index);
    }

  private:
    struct alignas(64) AlignedCounter
    {
        std::atomic<uint64_t> value{0};
    };
    void releaseAdmission(MediaPriority priority,
                          std::size_t reservedBytes);
    void removePendingSaturating(std::size_t bytes);

    MediaCongestionOptions options_;
    std::size_t highWatermarkBytes_{0};
    AlignedCounter pending_;
    AlignedCounter activeSubscribers_;
    AlignedCounter admitted_;
    AlignedCounter rejected_;
    std::array<AlignedCounter, 4> activeByPriority_{};
    std::array<AlignedCounter, 4> rejectedByPriority_{};
    alignas(64) std::atomic<double> loopLagMs_{0.0};
    std::atomic<ultrantor::TimerId> lagProbeTimer_{0};
};

struct SingleRange
{
    std::size_t offset{0};
    std::size_t length{0};
};

enum class SingleRangeResult
{
    None,
    Ok,
    Malformed,
    NotSatisfiable
};
DROGON_EXPORT SingleRangeResult parseSingleRangeHeader(
    std::string_view header,
    std::size_t fileSize,
    SingleRange &out);

DROGON_EXPORT std::string mediaContentTypeForPath(
    const std::string &path);

struct MediaHttpHandlerOptions
{
    std::string basePath{"/media"};
    std::string vodRoot;
    bool enableLive{true};
    bool enableHls{true};
    bool enableDash{true};
    std::size_t hlsWindowSegments{0};
    std::size_t perSubscriberCapBytes{4ull << 20};
    uint64_t defaultRenditionBandwidth{800000};
    std::string dashMimeType{"video/mp4"};
    std::string dashCodecs;
    std::string liveContentType{"application/octet-stream"};
    double livePollIntervalSeconds{0.25};
    std::size_t liveMaxSegmentsPerTick{8};
    std::size_t liveMaxBytesPerTick{1ull << 20};
    int vodCacheMaxAgeSeconds{3600};
    MediaPriority livePriority{MediaPriority::Normal};
};
class DROGON_EXPORT MediaHttpHandler
{
  public:
    MediaHttpHandler(std::shared_ptr<LiveStreamEngine> engine,
                     std::shared_ptr<MediaCongestionController> controller,
                     MediaHttpHandlerOptions options = {});

    void registerHandlers(drogon::HttpAppFramework &app);

    const MediaHttpHandlerOptions &options() const
    {
        return options_;
    }
    std::shared_ptr<LiveStreamEngine> engine()
    {
        return engine_;
    }
    std::shared_ptr<MediaCongestionController> controller()
    {
        return controller_;
    }

  private:
    std::shared_ptr<LiveStreamEngine> engine_;
    std::shared_ptr<MediaCongestionController> controller_;
    MediaHttpHandlerOptions options_;
};

}
}
