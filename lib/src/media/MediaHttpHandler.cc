#include <drogon/media/MediaHttpHandler.h>

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/media/DashManifest.h>
#include <drogon/media/HlsSegmenter.h>
#include <drogon/utils/Utilities.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <system_error>
#include <utility>

namespace drogon
{
namespace media
{

namespace
{

using MediaCallback = std::function<void(const HttpResponsePtr &)>;

std::string trimView(std::string_view value)
{
    const std::size_t first = value.find_first_not_of(" \t");
    if (first == std::string_view::npos)
        return {};
    const std::size_t last = value.find_last_not_of(" \t");
    return std::string{value.substr(first, last - first + 1)};
}

bool parseUnsignedStrict(std::string_view text, uint64_t &out)
{
    if (text.empty())
        return false;
    uint64_t value = 0;
    for (char c : text)
    {
        if (c < '0' || c > '9')
            return false;
        const uint64_t digit = static_cast<uint64_t>(c - '0');
        if (value > ((std::numeric_limits<uint64_t>::max)() - digit) / 10)
            return false;
        value = value * 10 + digit;
    }
    out = value;
    return true;
}

std::vector<std::string> splitPathSegments(const std::string &path)
{
    std::vector<std::string> segments;
    std::size_t pos = 0;
    while (pos < path.size())
    {
        const std::size_t slash = path.find('/', pos);
        const std::size_t end = slash == std::string::npos ? path.size()
                                                           : slash;
        if (end > pos)
            segments.push_back(path.substr(pos, end - pos));
        if (slash == std::string::npos)
            break;
        pos = slash + 1;
    }
    return segments;
}
std::vector<std::string> remainderSegments(
    const std::string &path,
    const std::string &basePath)
{
    const auto baseSegments = splitPathSegments(basePath);
    const auto pathSegments = splitPathSegments(path);
    if (pathSegments.size() < baseSegments.size())
        return {};
    for (std::size_t i = 0; i < baseSegments.size(); ++i)
    {
        if (pathSegments[i] != baseSegments[i])
            return {};
    }
    std::vector<std::string> remainder;
    remainder.reserve(pathSegments.size() - baseSegments.size());
    for (std::size_t i = baseSegments.size(); i < pathSegments.size(); ++i)
        remainder.push_back(utils::urlDecode(pathSegments[i]));
    return remainder;
}

bool isReservedChannel(const std::string &channel,
                       const MediaHttpHandlerOptions &options)
{
    return !options.vodRoot.empty() && channel == "vod";
}

HttpResponsePtr makeTextResponse(HttpStatusCode status,
                                 const char *body,
                                 const std::string &contentType)
{
    auto response = HttpResponse::newHttpResponse(status, CT_TEXT_PLAIN);
    response->setContentTypeString(contentType);
    response->setBody(body);
    response->addHeader("Access-Control-Allow-Origin", "*");
    return response;
}

void addNoStoreHeaders(HttpResponsePtr &response)
{
    response->addHeader("Cache-Control", "no-store");
}

std::string formatUtcIso8601(const ultrantor::Date &date)
{
    const struct tm value = date.tmStruct();
    char buf[64];
    std::snprintf(buf,
                  sizeof(buf),
                  "%04d-%02d-%02dT%02d:%02d:%02dZ",
                  value.tm_year + 1900,
                  value.tm_mon + 1,
                  value.tm_mday,
                  value.tm_hour,
                  value.tm_min,
                  value.tm_sec);
    return std::string{buf};
}

uint64_t estimateBandwidthBits(
    const std::shared_ptr<LiveStreamEngine> &engine,
    const std::string &channel,
    uint64_t fallbackBits)
{
    if (!engine)
        return fallbackBits == 0 ? 64000 : fallbackBits;
    const auto segments = engine->snapshotSegments(channel);
    if (segments.empty())
        return fallbackBits == 0 ? 64000 : fallbackBits;
    const uint64_t fallbackUs = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            engine->segmentDuration())
            .count());
    uint64_t totalBytes = 0;
    uint64_t totalDurationUs = 0;
    const std::size_t first =
        segments.size() > 10 ? segments.size() - 10 : 0;
    for (std::size_t i = first; i < segments.size(); ++i)
    {
        if (segments[i].data)
            totalBytes += segments[i].data->size();
        totalDurationUs += hlsSegmentDurationUs(segments, i, fallbackUs);
    }
    if (totalBytes == 0 || totalDurationUs == 0)
        return fallbackBits == 0 ? 64000 : fallbackBits;
    const uint64_t bits =
        (totalBytes * 8ull * 1000000ull) / totalDurationUs;
    return bits < 64000 ? 64000 : bits;
}

void handleHlsMediaPlaylist(
    const std::shared_ptr<LiveStreamEngine> &engine,
    const MediaHttpHandlerOptions &options,
    const HttpRequestPtr &req,
    MediaCallback &&callback)
{
    const auto remainder =
        remainderSegments(req->path(), options.basePath);
    if (!engine || remainder.size() != 2 ||
        !isValidChannelName(remainder[0]) ||
        remainder[1] != "playlist.m3u8" ||
        isReservedChannel(remainder[0], options))
    {
        callback(HttpResponse::newNotFoundResponse(req));
        return;
    }
    const std::string &channel = remainder[0];
    const auto segments = engine->snapshotSegments(channel);
    HlsPlaylistOptions playlistOptions;
    playlistOptions.windowSegments = options.hlsWindowSegments;
    playlistOptions.ended = engine->isEnded(channel);
    playlistOptions.eventMode = !playlistOptions.ended;
    playlistOptions.segmentExtension = "bin";
    auto response =
        HttpResponse::newHttpResponse(k200OK, CT_TEXT_PLAIN);
    response->setContentTypeString("application/vnd.apple.mpegurl");
    response->setBody(renderHlsMediaPlaylist(segments, playlistOptions));
    addNoStoreHeaders(response);
    response->addHeader("Access-Control-Allow-Origin", "*");
    callback(response);
}

void handleHlsMasterPlaylist(
    const std::shared_ptr<LiveStreamEngine> &engine,
    const MediaHttpHandlerOptions &options,
    const HttpRequestPtr &req,
    MediaCallback &&callback)
{
    const auto remainder =
        remainderSegments(req->path(), options.basePath);
    if (!engine || remainder.size() != 2 ||
        !isValidChannelName(remainder[0]) ||
        remainder[1] != "master.m3u8" ||
        isReservedChannel(remainder[0], options))
    {
        callback(HttpResponse::newNotFoundResponse(req));
        return;
    }
    HlsRendition rendition;
    rendition.name = remainder[0];
    rendition.uri = "playlist.m3u8";
    rendition.bandwidth = estimateBandwidthBits(engine,
                                                remainder[0],
                                                options.defaultRenditionBandwidth);
    auto response =
        HttpResponse::newHttpResponse(k200OK, CT_TEXT_PLAIN);
    response->setContentTypeString("application/vnd.apple.mpegurl");
    response->setBody(renderHlsMasterPlaylist({rendition}));
    addNoStoreHeaders(response);
    response->addHeader("Access-Control-Allow-Origin", "*");
    callback(response);
}

void handleSegment(
    const std::shared_ptr<LiveStreamEngine> &engine,
    const MediaHttpHandlerOptions &options,
    const HttpRequestPtr &req,
    MediaCallback &&callback)
{
    const auto remainder =
        remainderSegments(req->path(), options.basePath);
    if (!engine || remainder.size() != 2 ||
        !isValidChannelName(remainder[0]) ||
        isReservedChannel(remainder[0], options))
    {
        callback(HttpResponse::newNotFoundResponse(req));
        return;
    }
    const std::string &fileName = remainder[1];
    if (fileName.rfind("seg-", 0) != 0)
    {
        callback(HttpResponse::newNotFoundResponse(req));
        return;
    }
    const std::size_t dot = fileName.find('.', 4);
    if (dot == std::string::npos)
    {
        callback(HttpResponse::newNotFoundResponse(req));
        return;
    }
    uint64_t sequence = 0;
    if (!parseUnsignedStrict(
            std::string_view{fileName}.substr(4, dot - 4), sequence))
    {
        callback(HttpResponse::newNotFoundResponse(req));
        return;
    }
    auto segment = engine->segmentAt(remainder[0], sequence);
    if (!segment || !segment->data)
    {
        callback(HttpResponse::newNotFoundResponse(req));
        return;
    }
    const std::string &data = *segment->data;
    SingleRange range;
    const SingleRangeResult rangeResult = parseSingleRangeHeader(
        req->getHeader("Range"), data.size(), range);
    HttpResponsePtr response;
    if (rangeResult == SingleRangeResult::NotSatisfiable)
    {
        response = makeTextResponse(k416RequestedRangeNotSatisfiable,
                                    "",
                                    "text/plain; charset=utf-8");
        response->addHeader("Content-Range",
                            "bytes */" + std::to_string(data.size()));
        callback(response);
        return;
    }
    const bool isHead = req->method() == HttpMethod::Head;
    if (isHead)
    {
        // HEAD keeps the buffered shape (body is discarded for HEAD
        // by the server; avoids a chunked terminator on HEAD).
        if (rangeResult == SingleRangeResult::Ok)
        {
            response = HttpResponse::newHttpResponse(
                k206PartialContent, CT_APPLICATION_OCTET_STREAM);
            response->setBody(data.substr(range.offset, range.length));
        }
        else
        {
            response = HttpResponse::newHttpResponse(
                k200OK, CT_APPLICATION_OCTET_STREAM);
            response->setBody(data);
        }
    }
    else
    {
        // Zero-copy GET: stream a view into the segment's shared
        // string instead of copying the whole segment into a body.
        auto segmentData = segment->data;
        const std::size_t offset =
            rangeResult == SingleRangeResult::Ok ? range.offset : 0;
        const std::size_t length =
            rangeResult == SingleRangeResult::Ok ? range.length
                                                 : data.size();
        response = HttpResponse::newAsyncStreamResponse(
            [segmentData, offset, length](ResponseStreamPtr stream) {
                if (!stream)
                    return;
                if (length > 0)
                {
                    stream->send(
                        std::string_view{*segmentData}.substr(offset,
                                                              length));
                }
                stream->close();
            });
        response->setStatusCode(rangeResult == SingleRangeResult::Ok
                                    ? k206PartialContent
                                    : k200OK);
    }
    if (rangeResult == SingleRangeResult::Ok)
    {
        response->addHeader(
            "Content-Range",
            "bytes " + std::to_string(range.offset) + "-" +
                std::to_string(range.offset + range.length - 1) + "/" +
                std::to_string(data.size()));
    }
    response->setContentTypeString(segment->contentType.empty()
                                       ? std::string{
                                             "application/octet-stream"}
                                       : segment->contentType);
    response->addHeader(
        "Cache-Control",
        "public, max-age=31536000, immutable");
    response->addHeader("Accept-Ranges", "bytes");
    response->addHeader("Access-Control-Allow-Origin", "*");
    callback(response);
}

void handleDashManifest(
    const std::shared_ptr<LiveStreamEngine> &engine,
    const MediaHttpHandlerOptions &options,
    const HttpRequestPtr &req,
    MediaCallback &&callback)
{
    const auto remainder =
        remainderSegments(req->path(), options.basePath);
    if (!engine || remainder.size() != 2 ||
        !isValidChannelName(remainder[0]) ||
        remainder[1] != "manifest.mpd" ||
        isReservedChannel(remainder[0], options))
    {
        callback(HttpResponse::newNotFoundResponse(req));
        return;
    }
    const std::string &channel = remainder[0];
    const auto segments = engine->snapshotSegments(channel);
    const auto timeline = dashTimelineFromSegments(segments, 1000);
    if (timeline.empty())
    {
        callback(HttpResponse::newNotFoundResponse(req));
        return;
    }
    const bool ended = engine->isEnded(channel);

    DashRepresentation representation;
    representation.id = channel;
    representation.mimeType = options.dashMimeType;
    representation.codecs = options.dashCodecs;
    representation.bandwidth = estimateBandwidthBits(
        engine, channel, options.defaultRenditionBandwidth);
    representation.timescale = 1000;
    representation.mediaTemplate = "$RepresentationID$/seg-$Number$.m4s";
    representation.startNumber = timeline.front().number;
    representation.timelineSegments = timeline;

    DashAdaptationSet adaptationSet;
    adaptationSet.id = "0";
    const std::size_t slash = options.dashMimeType.find('/');
    adaptationSet.contentType =
        slash == std::string::npos ? std::string{"video"}
                                   : options.dashMimeType.substr(0, slash);
    adaptationSet.mimeType = options.dashMimeType;
    adaptationSet.representations.push_back(std::move(representation));

    DashManifestOptions manifestOptions;
    manifestOptions.dynamic = !ended;
    if (!ended)
    {
        const uint64_t spanUs =
            segments.size() > 1
                ? segments.back().startPtsUs - segments.front().startPtsUs
                : 0;
        const auto publish = ultrantor::Date::now();
        manifestOptions.publishTime = formatUtcIso8601(publish);
        manifestOptions.availabilityStartTime =
            formatUtcIso8601(publish.after(-static_cast<double>(spanUs) /
                                           1e6));
    }
    else
    {
        const uint64_t fallbackUs = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                engine->segmentDuration())
                .count());
        uint64_t totalUs = 0;
        for (std::size_t i = 0; i < segments.size(); ++i)
            totalUs += hlsSegmentDurationUs(segments, i, fallbackUs);
        manifestOptions.durationSeconds =
            static_cast<double>(totalUs) / 1e6;
        if (manifestOptions.durationSeconds <= 0.0)
            manifestOptions.durationSeconds = 1.0;
    }

    auto response =
        HttpResponse::newHttpResponse(k200OK, CT_TEXT_XML);
    response->setContentTypeString("application/dash+xml");
    response->setBody(renderDashMpd({adaptationSet}, manifestOptions));
    if (ended)
    {
        response->addHeader("Cache-Control", "public, max-age=60");
    }
    else
    {
        addNoStoreHeaders(response);
    }
    response->addHeader("Access-Control-Allow-Origin", "*");
    callback(response);
}

void handleVodFile(const MediaHttpHandlerOptions &options,
                   const HttpRequestPtr &req,
                   MediaCallback &&callback)
{
    const auto remainder =
        remainderSegments(req->path(), options.basePath);
    if (options.vodRoot.empty() || remainder.size() < 2 ||
        remainder[0] != "vod")
    {
        callback(HttpResponse::newNotFoundResponse(req));
        return;
    }
    std::filesystem::path candidate{options.vodRoot};
    for (std::size_t i = 1; i < remainder.size(); ++i)
    {
        const std::string &segment = remainder[i];
        if (segment.empty() || segment == "." || segment == ".." ||
            segment.find('/') != std::string::npos ||
            segment.find('\\') != std::string::npos ||
            segment.find('\0') != std::string::npos)
        {
            callback(HttpResponse::newNotFoundResponse(req));
            return;
        }
        candidate /= segment;
    }
    std::error_code error;
    const std::filesystem::path rootCanonical =
        std::filesystem::canonical(options.vodRoot, error);
    if (error)
    {
        callback(HttpResponse::newNotFoundResponse(req));
        return;
    }
    const std::filesystem::path candidateCanonical =
        std::filesystem::canonical(candidate, error);
    if (error)
    {
        callback(HttpResponse::newNotFoundResponse(req));
        return;
    }
    const std::string rootText = rootCanonical.string();
    const std::string candidateText = candidateCanonical.string();
    const bool insideRoot =
        candidateText.size() > rootText.size() &&
        candidateText.compare(0, rootText.size(), rootText) == 0 &&
        (rootText.back() == '/' || rootText.back() == '\\' ||
         candidateText[rootText.size()] == '/' ||
         candidateText[rootText.size()] == '\\');
    if (!insideRoot)
    {
        callback(HttpResponse::newNotFoundResponse(req));
        return;
    }
    const uintmax_t fileSize = std::filesystem::file_size(
        candidateCanonical, error);
    if (error || !std::filesystem::is_regular_file(candidateCanonical, error))
    {
        callback(HttpResponse::newNotFoundResponse(req));
        return;
    }
    const auto size = static_cast<std::size_t>(fileSize);
    const std::string mimeType = mediaContentTypeForPath(candidateText);

    SingleRange range;
    const SingleRangeResult rangeResult = parseSingleRangeHeader(
        req->getHeader("Range"), size, range);
    HttpResponsePtr response;
    if (rangeResult == SingleRangeResult::NotSatisfiable)
    {
        response = makeTextResponse(k416RequestedRangeNotSatisfiable,
                                    "",
                                    "text/plain; charset=utf-8");
        response->addHeader("Content-Range",
                            "bytes */" + std::to_string(size));
        callback(response);
        return;
    }
    if (rangeResult == SingleRangeResult::Ok)
    {
        response = HttpResponse::newFileResponse(candidateText,
                                                 range.offset,
                                                 range.length,
                                                 true,
                                                 "",
                                                 CT_NONE,
                                                 mimeType,
                                                 req);
    }
    else
    {
        response = HttpResponse::newFileResponse(candidateText,
                                                 "",
                                                 CT_NONE,
                                                 mimeType,
                                                 req);
    }
    response->addHeader("Accept-Ranges", "bytes");
    response->addHeader("Access-Control-Allow-Origin", "*");
    if (options.vodCacheMaxAgeSeconds > 0)
    {
        response->addHeader("Cache-Control",
                            "public, max-age=" +
                                std::to_string(options.vodCacheMaxAgeSeconds));
    }
    else
    {
        addNoStoreHeaders(response);
    }
    callback(response);
}

struct LiveStreamState
{
    std::shared_ptr<LiveStreamEngine> engine;
    std::shared_ptr<MediaCongestionController> controller;
    MediaCongestionController::AdmissionToken token;
    LiveStreamEngine::Subscription subscription;
    ResponseStreamPtr stream;
    ultrantor::EventLoop *loop{nullptr};
    ultrantor::TimerId timerId{0};
    MediaPriority priority{MediaPriority::Normal};
    MediaHttpHandlerOptions options;
    std::atomic<bool> closed{false};
};

void closeLiveStream(const std::shared_ptr<LiveStreamState> &state)
{
    if (state->closed.exchange(true, std::memory_order_acq_rel))
        return;
    if (state->loop && state->timerId != 0)
        state->loop->invalidateTimer(state->timerId);
    state->timerId = 0;
    if (state->stream)
    {
        state->stream->close();
        state->stream.reset();
    }
    state->token.release();
}

void pollLiveStream(const std::shared_ptr<LiveStreamState> &state)
{
    if (state->closed.load(std::memory_order_acquire) || !state->stream ||
        !state->engine)
        return;
    if (state->controller &&
        state->priority != MediaPriority::High &&
        state->controller->shouldShed(state->priority))
    {
        closeLiveStream(state);
        return;
    }
    const std::size_t maxSegments =
        state->options.liveMaxSegmentsPerTick == 0
            ? 1
            : state->options.liveMaxSegmentsPerTick;
    const std::size_t maxBytes =
        state->options.liveMaxBytesPerTick == 0
            ? std::numeric_limits<std::size_t>::max()
            : state->options.liveMaxBytesPerTick;

    const std::size_t subscriberCap =
        state->subscription.maxPendingBytes != 0
            ? state->subscription.maxPendingBytes
            : state->options.perSubscriberCapBytes;
    std::size_t sentBytes = 0;
    std::size_t sentSegments = 0;
    while (sentSegments < maxSegments)
    {
        // Backpressure: do not queue more into the stream than the
        // subscriber cap. Segments are committed below only after
        // they were actually queued, so a gated tick loses nothing.
        if (subscriberCap > 0 &&
            state->stream->pendingBytes() >= subscriberCap)
        {
            break;
        }
        auto segment = state->engine->peekNext(state->subscription);
        if (!segment)
            break;
        if (!segment->data || segment->data->empty())
        {
            state->engine->commitDelivered(state->subscription,
                                           segment->sequence);
            continue;
        }
        if (sentBytes > 0 && segment->data->size() > maxBytes - sentBytes)
            break;
        const bool delivered =
            state->stream->send(std::string_view{*segment->data});
        if (!delivered)
        {
            closeLiveStream(state);
            return;
        }
        state->engine->commitDelivered(state->subscription,
                                       segment->sequence);
        sentBytes += segment->data->size();
        sentSegments += 1;
    }

    if (!state->engine->peekNext(state->subscription) &&
        state->engine->isEnded(state->subscription.channel))
    {
        closeLiveStream(state);
    }
}

std::string escapeRegex(const std::string &text)
{
    std::string out;
    out.reserve(text.size() * 2);
    for (char c : text)
    {
        if (std::string{".^$*+?()[]{}|\\"}.find(c) != std::string::npos)
            out.push_back('\\');
        out.push_back(c);
    }
    return out;
}

}

MediaCongestionController::MediaCongestionController(
    MediaCongestionOptions options)
    : options_(options)
{
    if (options_.maxGlobalPendingBytes == 0)
        options_.maxGlobalPendingBytes = 256ull << 20;
    if (!(options_.highWatermarkRatio > 0.0) ||
        options_.highWatermarkRatio > 1.0)
        options_.highWatermarkRatio = 0.8;
    if (options_.retryAfterSeconds <= 0)
        options_.retryAfterSeconds = 1;
    highWatermarkBytes_ = static_cast<std::size_t>(
        static_cast<double>(options_.maxGlobalPendingBytes) *
        options_.highWatermarkRatio);
}

MediaCongestionController::AdmissionToken::~AdmissionToken()
{
    release();
}

MediaCongestionController::AdmissionToken::AdmissionToken(
    AdmissionToken &&other) noexcept
    : controller_(other.controller_),
      priority_(other.priority_),
      reservedBytes_(other.reservedBytes_),
      active_(other.active_)
{
    other.controller_ = nullptr;
    other.active_ = false;
    other.reservedBytes_ = 0;
}

MediaCongestionController::AdmissionToken &
MediaCongestionController::AdmissionToken::operator=(
    AdmissionToken &&other) noexcept
{
    if (this != &other)
    {
        release();
        controller_ = other.controller_;
        priority_ = other.priority_;
        reservedBytes_ = other.reservedBytes_;
        active_ = other.active_;
        other.controller_ = nullptr;
        other.active_ = false;
        other.reservedBytes_ = 0;
    }
    return *this;
}

void MediaCongestionController::AdmissionToken::release()
{
    if (!active_ || !controller_)
        return;
    active_ = false;
    auto controller = controller_;
    controller_ = nullptr;
    const std::size_t reserved = reservedBytes_;
    reservedBytes_ = 0;
    controller->releaseAdmission(priority_, reserved);
}

void MediaCongestionController::releaseAdmission(
    MediaPriority priority,
    std::size_t reservedBytes)
{
    removePendingSaturating(reservedBytes);
    activeSubscribers_.value.fetch_sub(1, std::memory_order_acq_rel);
    activeByPriority_[priorityIndex(priority)].value.fetch_sub(
        1, std::memory_order_acq_rel);
}

void MediaCongestionController::removePendingSaturating(std::size_t bytes)
{
    uint64_t current = pending_.value.load(std::memory_order_acquire);
    while (true)
    {
        const uint64_t next = current <= bytes ? 0 : current - bytes;
        if (pending_.value.compare_exchange_weak(current,
                                                 next,
                                                 std::memory_order_acq_rel))
            return;
    }
}

bool MediaCongestionController::shouldShed(MediaPriority priority) const
{
    if (options_.loopLagShedThresholdMs > 0.0 &&
        (priority == MediaPriority::Background ||
         priority == MediaPriority::Low) &&
        loopLagMs_.load(std::memory_order_acquire) >
            options_.loopLagShedThresholdMs)
        return true;
    const uint64_t pending =
        pending_.value.load(std::memory_order_acquire);
    if (highWatermarkBytes_ > 0 && pending >= highWatermarkBytes_ &&
        priority != MediaPriority::High)
        return true;
    return pending + options_.perSubscriberCapBytes >
           options_.maxGlobalPendingBytes;
}

MediaCongestionController::AdmissionToken
MediaCongestionController::tryAdmit(MediaPriority priority)
{
    return tryAdmit(priority, options_.perSubscriberCapBytes);
}

MediaCongestionController::AdmissionToken
MediaCongestionController::tryAdmit(MediaPriority priority,
                                    std::size_t reserveBytes)
{
    AdmissionToken token;
    auto reject = [this, priority]() {
        rejected_.value.fetch_add(1, std::memory_order_relaxed);
        rejectedByPriority_[priorityIndex(priority)].value.fetch_add(
            1, std::memory_order_relaxed);
        return AdmissionToken{};
    };

    if (options_.loopLagShedThresholdMs > 0.0 &&
        (priority == MediaPriority::Background ||
         priority == MediaPriority::Low) &&
        loopLagMs_.load(std::memory_order_acquire) >
            options_.loopLagShedThresholdMs)
        return reject();

    uint64_t pending =
        pending_.value.load(std::memory_order_acquire);
    if (highWatermarkBytes_ > 0 && pending >= highWatermarkBytes_ &&
        priority != MediaPriority::High)
        return reject();
    if (reserveBytes > options_.maxGlobalPendingBytes)
        return reject();

    while (true)
    {
        if (pending + reserveBytes >
            static_cast<uint64_t>(options_.maxGlobalPendingBytes))
            return reject();
        if (pending_.value.compare_exchange_weak(
                pending,
                pending + reserveBytes,
                std::memory_order_acq_rel))
            break;
    }

    uint64_t active =
        activeSubscribers_.value.load(std::memory_order_acquire);
    while (true)
    {
        if (active >= options_.maxSubscribers)
        {
            removePendingSaturating(reserveBytes);
            return reject();
        }
        if (activeSubscribers_.value.compare_exchange_weak(
                active,
                active + 1,
                std::memory_order_acq_rel))
            break;
    }

    activeByPriority_[priorityIndex(priority)].value.fetch_add(
        1, std::memory_order_acq_rel);
    admitted_.value.fetch_add(1, std::memory_order_relaxed);
    // Requires the controller to be shared-owned (the normal case:
    // enable_shared_from_this is part of the class contract).
    token.controller_ = shared_from_this();
    token.priority_ = priority;
    token.reservedBytes_ = reserveBytes;
    token.active_ = true;
    return token;
}

void MediaCongestionController::addPendingBytes(std::size_t bytes)
{
    pending_.value.fetch_add(bytes, std::memory_order_acq_rel);
}

void MediaCongestionController::removePendingBytes(std::size_t bytes)
{
    removePendingSaturating(bytes);
}

void MediaCongestionController::startLoopLagProbe(
    ultrantor::EventLoop *loop,
    double intervalSeconds)
{
    if (!loop || !(intervalSeconds > 0.0))
        return;
    if (lagProbeTimer_.load(std::memory_order_acquire) != 0)
        return;
    auto self = weak_from_this().lock();
    if (!self)
        return;
    auto deadline = std::make_shared<std::chrono::steady_clock::time_point>(
        std::chrono::steady_clock::now() +
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>(intervalSeconds)));
    const ultrantor::TimerId timer = loop->runEvery(
        intervalSeconds,
        [self, deadline, intervalSeconds]() {
            const auto now = std::chrono::steady_clock::now();
            double lagMs =
                std::chrono::duration<double, std::milli>(now - *deadline)
                    .count();
            if (lagMs < 0.0)
                lagMs = 0.0;
            self->setLoopLagEstimateMs(lagMs);
            *deadline =
                now + std::chrono::duration_cast<
                            std::chrono::steady_clock::duration>(
                            std::chrono::duration<double>(intervalSeconds));
        });
    lagProbeTimer_.store(timer, std::memory_order_release);
}

void MediaCongestionController::stopLoopLagProbe(ultrantor::EventLoop *loop)
{
    const ultrantor::TimerId timer =
        lagProbeTimer_.exchange(0, std::memory_order_acq_rel);
    if (loop && timer != 0)
        loop->invalidateTimer(timer);
}

SingleRangeResult parseSingleRangeHeader(std::string_view header,
                                         std::size_t fileSize,
                                         SingleRange &out)
{
    out = SingleRange{};
    const std::string text = trimView(header);
    if (text.empty())
        return SingleRangeResult::None;
    const std::size_t equals = text.find('=');
    if (equals == std::string::npos)
        return SingleRangeResult::Malformed;
    std::string unit = trimView(std::string_view{text}.substr(0, equals));
    std::transform(unit.begin(),
                   unit.end(),
                   unit.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (unit != "bytes")
        return SingleRangeResult::Malformed;
    const std::string spec =
        trimView(std::string_view{text}.substr(equals + 1));
    if (spec.empty() || spec.find(',') != std::string::npos)
        return SingleRangeResult::Malformed;
    const std::size_t dash = spec.find('-');
    if (dash == std::string::npos)
        return SingleRangeResult::Malformed;
    const std::string startText =
        trimView(std::string_view{spec}.substr(0, dash));
    const std::string endText =
        trimView(std::string_view{spec}.substr(dash + 1));
    if (startText.empty() && endText.empty())
        return SingleRangeResult::Malformed;

    auto isAllDigits = [](const std::string &value) {
        return !value.empty() &&
               std::all_of(value.begin(), value.end(), [](char c) {
                   return c >= '0' && c <= '9';
               });
    };
    enum class BoundResult
    {
        Ok,
        Malformed,
        Overflow
    };
    auto parseBound = [&isAllDigits](const std::string &value,
                                     uint64_t &result) {
        if (!isAllDigits(value))
            return BoundResult::Malformed;
        return parseUnsignedStrict(value, result) ? BoundResult::Ok
                                                  : BoundResult::Overflow;
    };

    if (fileSize == 0)
        return SingleRangeResult::NotSatisfiable;

    if (startText.empty())
    {
        uint64_t suffix = 0;
        const BoundResult bound = parseBound(endText, suffix);
        if (bound == BoundResult::Malformed)
            return SingleRangeResult::Malformed;
        if (bound == BoundResult::Overflow)
        {
            out.offset = 0;
            out.length = fileSize;
            return SingleRangeResult::Ok;
        }
        if (suffix == 0)
            return SingleRangeResult::NotSatisfiable;
        out.offset =
            suffix >= fileSize
                ? 0
                : fileSize - static_cast<std::size_t>(suffix);
        out.length = fileSize - out.offset;
        return SingleRangeResult::Ok;
    }

    uint64_t start = 0;
    const BoundResult startBound = parseBound(startText, start);
    if (startBound == BoundResult::Malformed)
        return SingleRangeResult::Malformed;
    if (startBound == BoundResult::Overflow)
        return SingleRangeResult::NotSatisfiable;
    if (start >= fileSize)
        return SingleRangeResult::NotSatisfiable;
    out.offset = static_cast<std::size_t>(start);
    if (endText.empty())
    {
        out.length = fileSize - out.offset;
        return SingleRangeResult::Ok;
    }
    uint64_t end = 0;
    const BoundResult endBound = parseBound(endText, end);
    if (endBound == BoundResult::Malformed)
        return SingleRangeResult::Malformed;
    if (endBound == BoundResult::Overflow)
    {
        out.length = fileSize - out.offset;
        return SingleRangeResult::Ok;
    }
    if (end < start)
        return SingleRangeResult::NotSatisfiable;
    if (end >= fileSize)
        end = fileSize - 1;
    out.length = static_cast<std::size_t>(end - start + 1);
    return SingleRangeResult::Ok;
}

std::string mediaContentTypeForPath(const std::string &path)
{
    const std::size_t slash = path.find_last_of('/');
    const std::size_t dot = path.find_last_of('.');
    if (dot == std::string::npos ||
        (slash != std::string::npos && dot < slash))
        return "application/octet-stream";
    std::string extension = path.substr(dot + 1);
    std::transform(extension.begin(),
                   extension.end(),
                   extension.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (extension == "mp4" || extension == "m4v")
        return "video/mp4";
    if (extension == "m3u8")
        return "application/vnd.apple.mpegurl";
    if (extension == "mpd")
        return "application/dash+xml";
    if (extension == "ts" || extension == "m2ts")
        return "video/mp2t";
    if (extension == "m4s")
        return "video/iso.segment";
    if (extension == "m4a")
        return "audio/mp4";
    if (extension == "aac")
        return "audio/aac";
    if (extension == "mp3")
        return "audio/mpeg";
    if (extension == "webm")
        return "video/webm";
    if (extension == "mov")
        return "video/quicktime";
    if (extension == "vtt")
        return "text/vtt";
    return "application/octet-stream";
}

MediaHttpHandler::MediaHttpHandler(
    std::shared_ptr<LiveStreamEngine> engine,
    std::shared_ptr<MediaCongestionController> controller,
    MediaHttpHandlerOptions options)
    : engine_(std::move(engine)),
      controller_(controller ? std::move(controller)
                             : std::make_shared<MediaCongestionController>()),
      options_(std::move(options))
{
    if (options_.basePath.empty())
        options_.basePath = "/media";
    if (options_.basePath.front() != '/')
        options_.basePath = "/" + options_.basePath;
    if (!(options_.livePollIntervalSeconds > 0.0))
        options_.livePollIntervalSeconds = 0.25;
}

void MediaHttpHandler::registerHandlers(drogon::HttpAppFramework &app)
{
    const std::string base = escapeRegex(options_.basePath);
    ultrantor::EventLoop *loop = app.getLoop();

    if (options_.enableHls)
    {
        auto engine = engine_;
        auto options = options_;
        app.registerHandlerViaRegex(
            "^" + base + "/([^/]+)/playlist\\.m3u8$",
            [engine, options](const HttpRequestPtr &req,
                              MediaCallback &&callback) {
                handleHlsMediaPlaylist(engine,
                                       options,
                                       req,
                                       std::move(callback));
            },
            {drogon::Get, drogon::Head},
            "MediaHttpHandler.hlsPlaylist");

        app.registerHandlerViaRegex(
            "^" + base + "/([^/]+)/master\\.m3u8$",
            [engine, options](const HttpRequestPtr &req,
                              MediaCallback &&callback) {
                handleHlsMasterPlaylist(engine,
                                        options,
                                        req,
                                        std::move(callback));
            },
            {drogon::Get, drogon::Head},
            "MediaHttpHandler.hlsMaster");

        app.registerHandlerViaRegex(
            "^" + base + "/([^/]+)/seg-[0-9]+\\.[A-Za-z0-9]+$",
            [engine, options](const HttpRequestPtr &req,
                              MediaCallback &&callback) {
                handleSegment(engine,
                              options,
                              req,
                              std::move(callback));
            },
            {drogon::Get, drogon::Head},
            "MediaHttpHandler.segment");
    }

    if (options_.enableDash)
    {
        auto engine = engine_;
        auto options = options_;
        app.registerHandlerViaRegex(
            "^" + base + "/([^/]+)/manifest\\.mpd$",
            [engine, options](const HttpRequestPtr &req,
                              MediaCallback &&callback) {
                handleDashManifest(engine,
                                   options,
                                   req,
                               std::move(callback));
            },
            {drogon::Get, drogon::Head},
            "MediaHttpHandler.dash");
    }

    if (options_.enableLive)
    {
        auto engine = engine_;
        auto controller = controller_;
        auto options = options_;
        app.registerHandlerViaRegex(
            "^" + base + "/([^/]+)/live$",
            [engine, controller, options, loop](
                const HttpRequestPtr &req,
                MediaCallback &&callback) {
                const auto remainder =
                    remainderSegments(req->path(), options.basePath);
                if (!engine || remainder.size() != 2 ||
                    !isValidChannelName(remainder[0]) ||
                    remainder[1] != "live" ||
                    isReservedChannel(remainder[0], options))
                {
                    callback(HttpResponse::newNotFoundResponse(req));
                    return;
                }
                const std::string &channel = remainder[0];
                auto token = controller->tryAdmit(
                    options.livePriority,
                    options.perSubscriberCapBytes);
                if (!token.admitted())
                {
                    auto response = makeTextResponse(
                        k503ServiceUnavailable,
                        "service unavailable\n",
                        "text/plain; charset=utf-8");
                    response->addHeader(
                        "Retry-After",
                        std::to_string(controller->retryAfterSeconds()));
                    addNoStoreHeaders(response);
                    callback(response);
                    return;
                }
                SubscriberOptions subscriberOptions;
                subscriberOptions.startAtLiveEdge = true;
                subscriberOptions.startAtKeyFrame = true;
                subscriberOptions.maxPendingBytes =
                    options.perSubscriberCapBytes;
                subscriberOptions.priority =
                    static_cast<int>(options.livePriority);
                auto subscription =
                    engine->subscribeTo(channel, subscriberOptions);
                if (!subscription)
                {
                    callback(HttpResponse::newNotFoundResponse(req));
                    return;
                }
                auto state = std::make_shared<LiveStreamState>();
                state->engine = engine;
                state->controller = controller;
                state->token = std::move(token);
                state->subscription = *subscription;
                state->priority = options.livePriority;
                state->options = options;

                auto response = HttpResponse::newAsyncStreamResponse(
                    [state, loop](ResponseStreamPtr stream) {
                        if (!stream)
                        {
                            closeLiveStream(state);
                            return;
                        }
                        state->stream = std::move(stream);
                        state->loop = loop ? loop : drogon::app().getLoop();
                        pollLiveStream(state);
                        if (!state->closed.load(
                                std::memory_order_acquire) &&
                            state->loop)
                        {
                            state->timerId = state->loop->runEvery(
                                state->options.livePollIntervalSeconds,
                                [state]() { pollLiveStream(state); });
                        }
                    });
                response->setContentTypeString(options.liveContentType);
                addNoStoreHeaders(response);
                response->addHeader("Access-Control-Allow-Origin", "*");
                response->addHeader("X-Accel-Buffering", "no");
                callback(response);
            },
            {drogon::Get},
            "MediaHttpHandler.live");
    }

    if (!options_.vodRoot.empty())
    {
        auto options = options_;
        app.registerHandlerViaRegex(
            "^" + base + "/vod/(.+)$",
            [options](const HttpRequestPtr &req,
                      MediaCallback &&callback) {
                handleVodFile(options, req, std::move(callback));
            },
            {drogon::Get, drogon::Head},
            "MediaHttpHandler.vod");
    }
}

}
}
