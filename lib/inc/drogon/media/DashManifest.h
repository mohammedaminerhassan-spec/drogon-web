#pragma once
#include <drogon/exports.h>
#include <drogon/media/LiveStreamEngine.h>

#include <cstdint>
#include <string>
#include <vector>

namespace drogon
{
namespace media
{
struct DashSegmentInfo
{
    uint64_t number{0};
    uint64_t startTimeTicks{0};
    uint64_t durationTicks{0};
};

struct DashRepresentation
{
    std::string id;
    std::string mimeType;
    std::string codecs;
    uint32_t width{0};
    uint32_t height{0};
    double frameRate{0.0};
    uint64_t bandwidth{0};
    uint64_t timescale{1000};
    std::string initialization;
    std::string mediaTemplate;
    uint64_t segmentDurationTicks{0};
    uint64_t startNumber{1};
    std::vector<DashSegmentInfo> timelineSegments;
};

struct DashAdaptationSet
{
    std::string id;
    std::string contentType;
    std::string mimeType;
    std::vector<DashRepresentation> representations;
};

struct DashManifestOptions
{
    bool dynamic{true};
    double durationSeconds{0.0};
    double minBufferTimeSeconds{1.5};
    uint64_t minimumUpdatePeriodSeconds{5};
    uint64_t timeShiftBufferDepthSeconds{60};
    std::string availabilityStartTime;
    std::string publishTime;
    std::string profiles;
};
DROGON_EXPORT bool validateDashManifest(
    const std::vector<DashAdaptationSet> &sets,
    const DashManifestOptions &options,
    std::string *error);
DROGON_EXPORT std::string renderDashMpd(
    const std::vector<DashAdaptationSet> &sets,
    const DashManifestOptions &options);
DROGON_EXPORT std::string formatIso8601Duration(double seconds);
DROGON_EXPORT std::vector<DashSegmentInfo> dashTimelineFromSegments(
    const std::vector<LiveSegment> &segments,
    uint64_t timescale);

}
}
