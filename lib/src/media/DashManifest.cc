#include <drogon/media/DashManifest.h>

#include <algorithm>
#include <cstdio>
#include <set>
#include <utility>

namespace drogon
{
namespace media
{

namespace
{

std::string escapeXmlAttribute(const std::string &value)
{
    std::string out;
    out.reserve(value.size());
    for (char c : value)
    {
        switch (c)
        {
            case '&':
                out.append("&amp;");
                break;
            case '<':
                out.append("&lt;");
                break;
            case '>':
                out.append("&gt;");
                break;
            case '"':
                out.append("&quot;");
                break;
            case '\'':
                out.append("&apos;");
                break;
            default:
                out.push_back(c);
                break;
        }
    }
    return out;
}

std::string formatDouble(double value)
{
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.3f", value);
    std::string text{buf};
    if (text.find('.') != std::string::npos)
    {
        while (!text.empty() && text.back() == '0')
            text.pop_back();
        if (!text.empty() && text.back() == '.')
            text.pop_back();
    }
    return text;
}

void appendAttr(std::string &out,
                const char *name,
                const std::string &value)
{
    if (value.empty())
        return;
    out.push_back(' ');
    out.append(name);
    out.append("=\"");
    out.append(escapeXmlAttribute(value));
    out.push_back('"');
}

void appendUIntAttr(std::string &out, const char *name, uint64_t value)
{
    if (value == 0)
        return;
    out.push_back(' ');
    out.append(name);
    out.append("=\"");
    out.append(std::to_string(value));
    out.push_back('"');
}

}

std::string formatIso8601Duration(double seconds)
{
    if (!(seconds > 0.0))
        return "PT0S";
    return "PT" + formatDouble(seconds) + "S";
}

bool validateDashManifest(const std::vector<DashAdaptationSet> &sets,
                          const DashManifestOptions &options,
                          std::string *error)
{
    auto fail = [error](const std::string &message) {
        if (error)
            *error = message;
        return false;
    };
    if (sets.empty())
        return fail("dash manifest needs at least one adaptation set");
    if (!options.dynamic && !(options.durationSeconds > 0.0))
        return fail("static dash manifest needs a positive duration");
    std::set<std::string> ids;
    for (const auto &set : sets)
    {
        if (set.representations.empty())
            return fail("adaptation set without representations");
        for (const auto &representation : set.representations)
        {
            if (representation.id.empty())
                return fail("representation without id");
            if (!ids.insert(representation.id).second)
                return fail("duplicate representation id: " +
                            representation.id);
            if (representation.bandwidth == 0)
                return fail("representation bandwidth must be positive: " +
                            representation.id);
            if (representation.timescale == 0)
                return fail("representation timescale must be positive: " +
                            representation.id);
            if (representation.timelineSegments.empty())
            {
                if (representation.segmentDurationTicks == 0)
                    return fail("representation needs a segment duration "
                                "or a timeline: " +
                                representation.id);
                if (representation.mediaTemplate.empty())
                    return fail("representation needs a media template: " +
                                representation.id);
            }
            else
            {
                if (representation.mediaTemplate.empty())
                    return fail("representation needs a media template: " +
                                representation.id);
                for (const auto &segment : representation.timelineSegments)
                {
                    if (segment.durationTicks == 0)
                        return fail("timeline segment duration must be "
                                    "positive: " +
                                    representation.id);
                }
            }
        }
    }
    return true;
}

std::string renderDashMpd(const std::vector<DashAdaptationSet> &sets,
                          const DashManifestOptions &options)
{
    std::string out =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<MPD xmlns=\"urn:mpeg:dash:schema:mpd:2011\"";
    appendAttr(out,
               "profiles",
               options.profiles.empty()
                   ? (options.dynamic
                          ? std::string{
                                "urn:mpeg:dash:profile:isoff-live:2011"}
                          : std::string{
                                "urn:mpeg:dash:profile:isoff-on-demand:2011"})
                   : options.profiles);
    appendAttr(out,
               "type",
               options.dynamic ? std::string{"dynamic"}
                               : std::string{"static"});
    appendAttr(out,
               "minBufferTime",
               formatIso8601Duration(options.minBufferTimeSeconds));
    if (!options.dynamic)
    {
        appendAttr(out,
                   "mediaPresentationDuration",
                   formatIso8601Duration(options.durationSeconds));
    }
    else
    {
        appendAttr(out,
                   "minimumUpdatePeriod",
                   formatIso8601Duration(
                       static_cast<double>(options.minimumUpdatePeriodSeconds)));
        appendAttr(out,
                   "timeShiftBufferDepth",
                   formatIso8601Duration(
                       static_cast<double>(options.timeShiftBufferDepthSeconds)));
        appendAttr(out, "availabilityStartTime", options.availabilityStartTime);
        appendAttr(out, "publishTime", options.publishTime);
    }
    out.append(">\n<Period id=\"0\" start=\"PT0S\">\n");

    for (const auto &set : sets)
    {
        out.append("<AdaptationSet segmentAlignment=\"true\"");
        appendAttr(out, "id", set.id);
        appendAttr(out, "contentType", set.contentType);
        appendAttr(out, "mimeType", set.mimeType);
        out.append(">\n");
        for (const auto &representation : set.representations)
        {
            out.append("<Representation");
            appendAttr(out, "id", representation.id);
            appendAttr(out, "mimeType", representation.mimeType);
            appendAttr(out, "codecs", representation.codecs);
            appendUIntAttr(out, "bandwidth", representation.bandwidth);
            appendUIntAttr(out, "width", representation.width);
            appendUIntAttr(out, "height", representation.height);
            if (representation.frameRate > 0.0)
                appendAttr(out, "frameRate", formatDouble(representation.frameRate));
            out.append(">\n");

            out.append("<SegmentTemplate");
            appendUIntAttr(out, "timescale", representation.timescale);
            appendUIntAttr(out, "startNumber", representation.startNumber);
            if (representation.timelineSegments.empty())
            {
                appendUIntAttr(out,
                               "duration",
                               representation.segmentDurationTicks);
                appendAttr(out, "media", representation.mediaTemplate);
                appendAttr(out, "initialization", representation.initialization);
                out.append("/>\n");
            }
            else
            {
                appendAttr(out, "media", representation.mediaTemplate);
                appendAttr(out, "initialization", representation.initialization);
                out.append(">\n<SegmentTimeline>\n");
                const auto &timeline = representation.timelineSegments;
                std::size_t i = 0;
                while (i < timeline.size())
                {
                    std::size_t run = 0;
                    while (i + run + 1 < timeline.size() &&
                           timeline[i + run + 1].durationTicks ==
                               timeline[i].durationTicks)
                    {
                        run += 1;
                    }
                    out.append("<S");
                    appendUIntAttr(out, "t", timeline[i].startTimeTicks);
                    appendUIntAttr(out, "d", timeline[i].durationTicks);
                    if (run > 0)
                        appendUIntAttr(out, "r", run);
                    out.append("/>\n");
                    i += run + 1;
                }
                out.append("</SegmentTimeline>\n</SegmentTemplate>\n");
            }
            out.append("</Representation>\n");
        }
        out.append("</AdaptationSet>\n");
    }
    out.append("</Period>\n</MPD>\n");
    return out;
}

std::vector<DashSegmentInfo> dashTimelineFromSegments(
    const std::vector<LiveSegment> &segments,
    uint64_t timescale)
{
    std::vector<DashSegmentInfo> out;
    if (timescale == 0)
        return out;
    out.reserve(segments.size());
    for (std::size_t i = 0; i < segments.size(); ++i)
    {
        const LiveSegment &segment = segments[i];
        uint64_t durationUs = segment.durationUs;
        if (i + 1 < segments.size() &&
            segments[i + 1].startPtsUs > segment.startPtsUs)
        {
            durationUs = segments[i + 1].startPtsUs - segment.startPtsUs;
        }
        if (durationUs == 0 && segment.endPtsUs > segment.startPtsUs)
            durationUs = segment.endPtsUs - segment.startPtsUs;
        if (durationUs == 0)
            continue;
        DashSegmentInfo info;
        info.number = segment.sequence;
        const uint64_t basePtsUs = segments.front().startPtsUs;
        const uint64_t relativeUs = segment.startPtsUs >= basePtsUs
                                        ? segment.startPtsUs - basePtsUs
                                        : 0;
        info.startTimeTicks = (relativeUs * timescale) / 1000000ull;
        info.durationTicks = (durationUs * timescale) / 1000000ull;
        if (info.durationTicks == 0)
            info.durationTicks = 1;
        out.push_back(info);
    }
    return out;
}

}
}
