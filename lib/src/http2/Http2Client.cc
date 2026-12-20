#include "Http2Client.h"

#include "../HttpAppFrameworkImpl.h"
#include "../HttpFileUploadRequest.h"
#include "../HttpRequestImpl.h"
#include "../HttpResponseImpl.h"
#include "../HttpUtils.h"
#include <drogon/HttpResponse.h>
#include <drogon/utils/Utilities.h>
#include <ultrantor/utils/Logger.h>
#include <limits>
#include <mutex>

#ifdef USE_HTTP2
#include <nghttp2/nghttp2.h>
#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace drogon
{

namespace
{
// Cap on informational (1xx) header blocks per stream: each block resets the
// header counters, so without a cap a malicious server could keep a request
// alive indefinitely by streaming 1xx blocks.
constexpr size_t kMaxInterimHeaderBlocks = 8;
}  // namespace

struct Http2RequestHolder
{
    HttpRequestPtr req;
    std::string_view bodyView;
    size_t offset{0};
};

struct Http2ClientStreamState
{
    int32_t streamId{0};
    HttpRequestPtr req;
    std::shared_ptr<Http2RequestHolder> reqHolder;
    HttpResponseImplPtr resp;
    bool isHead{false};
    bool ambiguousBlock{false};
    bool trailersPhase{false};
    bool blockDiscarding{false};
    bool blockFinalStatus{false};
    bool inPushPromise{false};
    bool finalHeadersReceived{false};
    bool dataStarted{false};
    bool responseStarted{false};
    bool streamConsumedAny{false};
    bool completed{false};
    size_t headerCount{0};
    size_t headerBytes{0};
    size_t trailerCount{0};
    size_t trailerBytes{0};
    size_t streamedBytes{0};
    size_t interimBlockCount{0};
    size_t windowPending{0};
    std::string body;
    ultrantor::TimerId timerId{ultrantor::InvalidTimerId};
    bool timerArmed{false};
    uint64_t generation{0};
};

struct Http2ClientSession::Impl
{
    ultrantor::TcpConnectionPtr conn;
    std::string authority;
    nghttp2_session *session{nullptr};
    nghttp2_session_callbacks *callbacks{nullptr};
    std::weak_ptr<Http2ClientSession> self;
    Callbacks clientCallbacks;
    bool closed{false};
    int recvDepth{0};
    bool writePending{false};
    bool goawayReceived{false};
    bool goawayShutdownDone{false};
    int32_t goawayLastStreamId{0};
    uint32_t serverMaxConcurrentStreams{0};
    size_t sendProgress{0};
    size_t connWindowPending{0};
    size_t maxHeaderCount{100};
    size_t maxHeaderBytes{64 * 1024};
    size_t maxBodyBytes{64 * 1024 * 1024};
    uint64_t nextGeneration{0};
    std::unordered_map<int32_t, std::shared_ptr<Http2ClientStreamState>>
        streams;
    std::vector<std::shared_ptr<Http2RequestHolder>> liveReqHolders;
    std::string headerScratch;

    ~Impl()
    {
        destroySession();
        if (callbacks)
        {
            nghttp2_session_callbacks_del(callbacks);
            callbacks = nullptr;
        }
    }
    void destroySession()
    {
        if (session)
        {
            nghttp2_session_del(session);
            session = nullptr;
        }
        liveReqHolders.clear();
    }

    std::shared_ptr<Http2ClientStreamState> findStream(int32_t streamId)
    {
        auto it = streams.find(streamId);
        return it == streams.end() ? nullptr : it->second;
    }

    void releaseHolder(Http2RequestHolder *holder)
    {
        for (size_t i = 0; i < liveReqHolders.size(); ++i)
        {
            if (liveReqHolders[i].get() == holder)
            {
                liveReqHolders[i] = std::move(liveReqHolders.back());
                liveReqHolders.pop_back();
                break;
            }
        }
    }

    void requestFlush()
    {
        writePending = true;
        if (recvDepth == 0)
        {
            flushWrites();
        }
    }
    void flushWrites()
    {
        if (closed || !session || recvDepth > 0)
        {
            writePending = true;
            return;
        }
        writePending = false;
        while (nghttp2_session_want_write(session))
        {
            const size_t before = sendProgress;
            const int rc = nghttp2_session_send(session);
            if (rc != 0)
            {
                LOG_TRACE << "nghttp2 client session_send stopped: " << rc;
                break;
            }
            if (sendProgress == before)
            {
                break;
            }
        }
    }
    void maybeFlushWindow(const std::shared_ptr<Http2ClientStreamState> &state,
                          bool force)
    {
        static constexpr size_t kThreshold = 32 * 1024;
        if (!session || closed)
        {
            return;
        }
        if (state && (force || state->windowPending >= kThreshold))
        {
            auto inc = static_cast<int32_t>(
                (std::min)(state->windowPending,
                           static_cast<size_t>((std::numeric_limits<int32_t>::max)())));
            if (inc > 0)
            {
                nghttp2_submit_window_update(session,
                                             NGHTTP2_FLAG_NONE,
                                             state->streamId,
                                             inc);
                state->windowPending -= static_cast<size_t>(inc);
            }
        }
        if (force || connWindowPending >= kThreshold)
        {
            auto inc = static_cast<int32_t>(
                (std::min)(connWindowPending,
                           static_cast<size_t>((std::numeric_limits<int32_t>::max)())));
            if (inc > 0)
            {
                nghttp2_submit_window_update(session,
                                             NGHTTP2_FLAG_NONE,
                                             0,
                                             inc);
                connWindowPending -= static_cast<size_t>(inc);
            }
        }
        requestFlush();
    }

    void disarmTimer(const std::shared_ptr<Http2ClientStreamState> &state)
    {
        if (state->timerArmed)
        {
            if (conn)
            {
                conn->getLoop()->invalidateTimer(state->timerId);
            }
            state->timerArmed = false;
            state->timerId = ultrantor::InvalidTimerId;
        }
    }

    HttpResponseImplPtr finalizeResponse(
        const std::shared_ptr<Http2ClientStreamState> &state)
    {
        if (!state->streamConsumedAny && !state->body.empty())
        {
            state->resp->setBody(std::move(state->body));
        }
        if (conn)
        {
            state->resp->setPeerCertificate(conn->peerCertificate());
        }
        return state->resp;
    }
    void completeStream(const std::shared_ptr<Http2ClientStreamState> &state,
                        ReqResult result,
                        const HttpResponseImplPtr &resp)
    {
        if (state->completed)
        {
            return;
        }
        state->completed = true;
        disarmTimer(state);
        streams.erase(state->streamId);
        auto onComplete = clientCallbacks.onComplete;
        if (onComplete)
        {
            onComplete(state->streamId,
                       result,
                       resp,
                       state->responseStarted,
                       state->streamedBytes);
        }
        if (goawayReceived && streams.empty() && !goawayShutdownDone &&
            recvDepth == 0 && conn && conn->connected())
        {
            goawayShutdownDone = true;
            conn->shutdown();
        }
    }

    void failBadResponse(const std::shared_ptr<Http2ClientStreamState> &state)
    {
        if (state->completed)
        {
            return;
        }
        if (session)
        {
            nghttp2_submit_rst_stream(session,
                                      NGHTTP2_FLAG_NONE,
                                      state->streamId,
                                      NGHTTP2_CANCEL);
        }
        completeStream(state, ReqResult::BadResponse, nullptr);
    }

    bool cancelStream(int32_t streamId, ReqResult result)
    {
        auto state = findStream(streamId);
        if (!state || state->completed)
            return false;
        if (session)
        {
            nghttp2_submit_rst_stream(session,
                                      NGHTTP2_FLAG_NONE,
                                      streamId,
                                      NGHTTP2_CANCEL);
        }
        completeStream(state, result, nullptr);
        requestFlush();
        return true;
    }

    // Terminates every in-flight stream and notifies the client callbacks.
    // Used on fatal session errors: waiting for the TCP close callback to
    // arrive can stall requests indefinitely (e.g. black-holing peer), and
    // the per-stream timers must not be the only safety net.
    void failStreamsAndNotify(ReqResult result)
    {
        std::vector<std::shared_ptr<Http2ClientStreamState>> states;
        states.reserve(streams.size());
        for (auto &kv : streams)
            states.push_back(kv.second);
        streams.clear();
        for (auto &state : states)
        {
            disarmTimer(state);
            if (state->completed)
                continue;
            state->completed = true;
            auto onComplete = clientCallbacks.onComplete;
            if (onComplete)
            {
                onComplete(state->streamId,
                           result,
                           nullptr,
                           state->responseStarted,
                           state->streamedBytes);
            }
        }
    }

    void onStreamTimeout(int32_t streamId, uint64_t generation)
    {
        auto state = findStream(streamId);
        if (!state || state->completed || state->generation != generation)
        {
            return;
        }
        if (session)
        {
            nghttp2_submit_rst_stream(session,
                                      NGHTTP2_FLAG_NONE,
                                      streamId,
                                      NGHTTP2_CANCEL);
        }
        completeStream(state, ReqResult::Timeout, nullptr);
        requestFlush();
    }

    bool canSubmit() const
    {
        if (closed || goawayReceived || !session)
        {
            return false;
        }
        if (serverMaxConcurrentStreams > 0 &&
            streams.size() >= serverMaxConcurrentStreams)
        {
            return false;
        }
        return true;
    }

    bool submitRequest(const HttpRequestPtr &req,
                       double timeoutSeconds,
                       int32_t *streamIdOut);

    static ssize_t requestReadCallback(nghttp2_session *session,
                                       int32_t streamId,
                                       uint8_t *buf,
                                       size_t length,
                                       uint32_t *dataFlags,
                                       nghttp2_data_source *source,
                                       void *userData);
};
static std::string buildRequestPath(const HttpRequestImpl *reqImpl)
{
    std::string path = reqImpl->path();
    std::string result;
    if (path == "*")
    {
        result = "*";
    }
    else
    {
        const std::string &original = reqImpl->getOriginalPath();
        if (original != path)
            result = original;
        else
            result = utils::urlEncodePath(path);
        if (result.empty())
        {
            result = "/";
        }
        else if (result[0] != '/')
        {
            result.insert(result.begin(), '/');
        }
    }
    if (!reqImpl->query().empty())
    {
        result += "?";
        result += reqImpl->query();
    }
    return result;
}

bool Http2ClientSession::Impl::submitRequest(const HttpRequestPtr &req,
                                             double timeoutSeconds,
                                             int32_t *streamIdOut)
{
    if (!canSubmit() || !req)
    {
        return false;
    }
    auto *reqImpl = static_cast<HttpRequestImpl *>(req.get());
    if (dynamic_cast<HttpFileUploadRequest *>(reqImpl) != nullptr)
    {
        return false;
    }
    const std::string_view bodyView = reqImpl->bodyView();
    const bool passThrough = reqImpl->passThrough();
    std::string arena;
    struct FieldRef
    {
        size_t nameOff{0};
        size_t nameLen{0};
        size_t valueOff{0};
        size_t valueLen{0};
    };
    std::vector<FieldRef> fields;
    fields.reserve(req->headers().size() + 8);
    const auto appendField = [&](const std::string &name,
                                 const std::string &value) {
        FieldRef ref{};
        ref.nameOff = arena.size();
        arena.append(name);
        ref.nameLen = name.size();
        ref.valueOff = arena.size();
        arena.append(value);
        ref.valueLen = value.size();
        fields.push_back(ref);
    };
    appendField(":method", std::string(req->methodString()));
    appendField(":scheme", conn->isSSLConnection() ? "https" : "http");
    {
        std::string authority = req->getHeader("host");
        if (authority.empty())
        {
            authority = this->authority;
        }
        appendField(":authority", authority);
    }
    appendField(":path", buildRequestPath(reqImpl));

    const auto &headers = req->headers();
    const bool hasContentType = headers.find("content-type") != headers.end();
    const auto contentLengthIt = headers.find("content-length");
    const bool hasUserContentLength = contentLengthIt != headers.end();

    for (const auto &kv : headers)
    {
        const std::string &name = kv.first;
        const std::string &value = kv.second;
        if (!name.empty() && name[0] == ':')
        {
            continue;
        }
        if (name == "host" || name == "content-length" ||
            name == "connection" || name == "transfer-encoding" ||
            name == "keep-alive" || name == "upgrade" ||
            name == "proxy-connection" ||
            (name == "te" && value != "trailers"))
        {
            continue;
        }
        appendField(name, value);
    }

    if (!hasContentType)
    {
        const auto ct = req->contentType();
        if (ct != CT_NONE && ct != CT_CUSTOM)
        {
            const auto mime = contentTypeToMime(ct);
            if (!mime.empty())
            {
                appendField("content-type",
                            std::string(mime.data(), mime.size()));
            }
        }
    }
    if (passThrough && hasUserContentLength)
    {
        appendField("content-length", contentLengthIt->second);
    }
    else if (!bodyView.empty())
    {
        appendField("content-length", std::to_string(bodyView.size()));
    }
    else if (hasUserContentLength)
    {
        appendField("content-length", contentLengthIt->second);
    }

    if (!req->cookies().empty())
    {
        std::string cookieHeader;
        for (const auto &kv : req->cookies())
        {
            if (!cookieHeader.empty())
            {
                cookieHeader += "; ";
            }
            cookieHeader += kv.first;
            cookieHeader += "=";
            cookieHeader += kv.second;
        }
        appendField("cookie", cookieHeader);
    }
    std::shared_ptr<Http2RequestHolder> holderForSubmit;
    if (!bodyView.empty())
    {
        holderForSubmit = std::make_shared<Http2RequestHolder>();
        holderForSubmit->req = req;
        holderForSubmit->bodyView = bodyView;
    }
    std::vector<nghttp2_nv> nvs;
    nvs.reserve(fields.size());
    for (const auto &field : fields)
    {
        nghttp2_nv nv{};
        nv.name = reinterpret_cast<uint8_t *>(arena.data() + field.nameOff);
        nv.value =
            reinterpret_cast<uint8_t *>(arena.data() + field.valueOff);
        nv.namelen = field.nameLen;
        nv.valuelen = field.valueLen;
        nv.flags = NGHTTP2_NV_FLAG_NONE;
        nvs.push_back(nv);
    }

    nghttp2_data_provider provider{};
    const nghttp2_data_provider *providerPtr = nullptr;
    if (!bodyView.empty())
    {
        provider.source.ptr = holderForSubmit.get();
        provider.read_callback = &requestReadCallback;
        providerPtr = &provider;
    }
    const int32_t streamId = nghttp2_submit_request(session,
                                                    nullptr,
                                                    nvs.data(),
                                                    nvs.size(),
                                                    providerPtr,
                                                    nullptr);
    if (streamId < 0)
    {
        LOG_TRACE << "nghttp2_submit_request failed: " << streamId;
        return false;
    }

    auto state = std::make_shared<Http2ClientStreamState>();
    state->streamId = streamId;
    state->req = req;
    state->isHead = (req->method() == Head);
    state->resp = std::make_shared<HttpResponseImpl>();
    state->resp->setVersion(Version::kHttp11);
    if (providerPtr != nullptr)
    {
        state->reqHolder = holderForSubmit;
        liveReqHolders.push_back(holderForSubmit);
    }
    streams.emplace(streamId, state);
    if (streamIdOut != nullptr)
    {
        *streamIdOut = streamId;
    }
    if (timeoutSeconds > 0 && conn)
    {
        const uint64_t generation = ++nextGeneration;
        state->generation = generation;
        state->timerId = conn->getLoop()->runAfter(
            timeoutSeconds,
            [weakSelf = self, streamId, generation]() {
                if (auto sessionPtr = weakSelf.lock())
                {
                    sessionPtr->impl_->onStreamTimeout(streamId, generation);
                }
            });
        state->timerArmed = true;
    }
    requestFlush();
    return true;
}

ssize_t Http2ClientSession::Impl::requestReadCallback(
    nghttp2_session *session,
    int32_t streamId,
    uint8_t *buf,
    size_t length,
    uint32_t *dataFlags,
    nghttp2_data_source *source,
    void *userData)
{
    (void)session;
    (void)streamId;
    auto *impl = static_cast<Impl *>(userData);
    auto *holder = static_cast<Http2RequestHolder *>(source->ptr);
    *dataFlags = NGHTTP2_DATA_FLAG_NONE;
    if (holder->offset >= holder->bodyView.size())
    {
        *dataFlags |= NGHTTP2_DATA_FLAG_EOF;
        impl->releaseHolder(holder);
        return 0;
    }
    const size_t n =
        (std::min)(length, holder->bodyView.size() - holder->offset);
    std::memcpy(buf, holder->bodyView.data() + holder->offset, n);
    holder->offset += n;
    if (holder->offset >= holder->bodyView.size())
    {
        *dataFlags |= NGHTTP2_DATA_FLAG_EOF;
        impl->releaseHolder(holder);
    }
    return static_cast<ssize_t>(n);
}
ssize_t http2ClientSendCallback(nghttp2_session *session,
                                const uint8_t *data,
                                size_t length,
                                int flags,
                                void *userData)
{
    (void)session;
    (void)flags;
    auto *impl = static_cast<Http2ClientSession::Impl *>(userData);
    if (impl->closed || !impl->conn ||
        !impl->conn->connected())
    {
        return NGHTTP2_ERR_WOULDBLOCK;
    }
    impl->conn->send(static_cast<const void *>(data), length);
    impl->sendProgress += length;
    if (impl->clientCallbacks.onWireBytes)
    {
        impl->clientCallbacks.onWireBytes(length, 0);
    }
    return static_cast<ssize_t>(length);
}

int http2ClientOnBeginHeaders(nghttp2_session *session,
                              const nghttp2_frame *frame,
                              void *userData)
{
    (void)session;
    auto *impl = static_cast<Http2ClientSession::Impl *>(userData);
    if (frame->hd.type == NGHTTP2_PUSH_PROMISE)
    {
        if (auto state = impl->findStream(frame->hd.stream_id))
        {
            state->inPushPromise = true;
        }
        return 0;
    }
    if (frame->hd.type != NGHTTP2_HEADERS)
    {
        return 0;
    }
    auto state = impl->findStream(frame->hd.stream_id);
    if (!state || state->completed)
    {
        return 0;
    }
    state->blockDiscarding = false;
    state->blockFinalStatus = false;
    if (frame->headers.cat == NGHTTP2_HCAT_HEADERS)
    {
        state->ambiguousBlock = true;
    }
    return 0;
}

int http2ClientOnHeader(nghttp2_session *session,
                        const nghttp2_frame *frame,
                        const uint8_t *name,
                        size_t namelen,
                        const uint8_t *value,
                        size_t valuelen,
                        uint8_t flags,
                        void *userData)
{
    (void)session;
    (void)flags;
    auto *impl = static_cast<Http2ClientSession::Impl *>(userData);
    auto state = impl->findStream(frame->hd.stream_id);
    if (!state || state->completed || state->inPushPromise)
    {
        return 0;
    }
    const std::string_view nameSv(reinterpret_cast<const char *>(name),
                                  namelen);
    const std::string_view valueSv(reinterpret_cast<const char *>(value),
                                   valuelen);
    if (state->ambiguousBlock && nameSv != ":status" &&
        !state->blockDiscarding && !state->blockFinalStatus)
    {
        state->ambiguousBlock = false;
        state->trailersPhase = true;
    }

    if (state->trailersPhase)
    {
        ++state->trailerCount;
        state->trailerBytes += namelen + valuelen + 4;
        if (state->trailerCount > 100 || state->trailerBytes > 64 * 1024)
        {
            impl->failBadResponse(state);
            return 0;
        }
        if (!nameSv.empty() && nameSv[0] == ':')
        {
            return 0;
        }
        std::string field = "x-h2-trailer-";
        field.append(nameSv.data(), nameSv.size());
        const std::string &existing = state->resp->getHeaderBy(field);
        if (!existing.empty())
        {
            state->resp->addHeader(
                field, existing + ", " + std::string(valueSv));
        }
        else
        {
            state->resp->addHeader(field, std::string(valueSv));
        }
        return 0;
    }

    ++state->headerCount;
    state->headerBytes += namelen + valuelen + 4;
    if (state->headerCount > impl->maxHeaderCount ||
        state->headerBytes > impl->maxHeaderBytes)
    {
        impl->failBadResponse(state);
        return 0;
    }

    if (nameSv == ":status")
    {
        int code = 0;
        const auto *begin = valueSv.data();
        const auto *end = begin + valueSv.size();
        const auto parsed = std::from_chars(begin, end, code);
        if (parsed.ec != std::errc() || parsed.ptr != end || code < 100 ||
            code > 599)
        {
            impl->failBadResponse(state);
            return 0;
        }
        if (code >= 100 && code < 200 && code != k101SwitchingProtocols)
        {
            state->blockDiscarding = true;
            return 0;
        }
        if (code == k101SwitchingProtocols || state->dataStarted ||
            state->trailersPhase)
        {
            impl->failBadResponse(state);
            return 0;
        }
        state->blockFinalStatus = true;
        state->blockDiscarding = false;
        state->responseStarted = true;
        state->resp->setStatusCode(static_cast<HttpStatusCode>(code));
        return 0;
    }
    if (!nameSv.empty() && nameSv[0] == ':')
    {
        return 0;
    }
    if (state->blockDiscarding)
    {
        return 0;
    }
    if (nameSv == "connection" || nameSv == "transfer-encoding" ||
        nameSv == "keep-alive" || nameSv == "upgrade" ||
        nameSv == "proxy-connection" ||
        (nameSv == "te" && valueSv != "trailers"))
    {
        return 0;
    }
    auto &line = impl->headerScratch;
    line.clear();
    line.reserve(namelen + 2 + valuelen);
    line.append(nameSv.data(), nameSv.size());
    line.append(": ");
    line.append(valueSv.data(), valueSv.size());
    if (!state->resp->addHeader(std::string_view(line)))
    {
        impl->failBadResponse(state);
    }
    return 0;
}

int http2ClientOnDataChunkRecv(nghttp2_session *session,
                               uint8_t flags,
                               int32_t streamId,
                               const uint8_t *data,
                               size_t len,
                               void *userData)
{
    (void)session;
    (void)flags;
    auto *impl = static_cast<Http2ClientSession::Impl *>(userData);
    auto state = impl->findStream(streamId);
    if (!state)
    {
        impl->connWindowPending += len;
        impl->maybeFlushWindow(nullptr, false);
        return 0;
    }
    state->windowPending += len;
    impl->connWindowPending += len;
    impl->maybeFlushWindow(state, false);
    if (state->completed)
    {
        return 0;
    }
    if (!state->finalHeadersReceived)
    {
        impl->failBadResponse(state);
        return 0;
    }
    state->dataStarted = true;
    const int status = static_cast<int>(state->resp->statusCode());
    if (state->isHead || status == static_cast<int>(k204NoContent) ||
        status == static_cast<int>(k304NotModified))
    {
        return 0;
    }
    state->responseStarted = true;
    bool consumed = false;
    if (impl->clientCallbacks.onData)
    {
        auto onData = impl->clientCallbacks.onData;
        consumed = onData(streamId,
                          reinterpret_cast<const char *>(data),
                          len);
    }
    if (consumed)
    {
        state->streamConsumedAny = true;
        state->streamedBytes += len;
    }
    else if (len > 0)
    {
        if (impl->maxBodyBytes > 0 &&
            len > impl->maxBodyBytes - state->body.size())
        {
            impl->failBadResponse(state);
            return 0;
        }
        state->body.append(reinterpret_cast<const char *>(data), len);
    }
    return 0;
}

int http2ClientOnFrameRecv(nghttp2_session *session,
                           const nghttp2_frame *frame,
                           void *userData)
{
    (void)session;
    auto *impl = static_cast<Http2ClientSession::Impl *>(userData);
    const bool endStream = (frame->hd.flags & NGHTTP2_FLAG_END_STREAM) != 0;

    if (frame->hd.type == NGHTTP2_PUSH_PROMISE)
    {
        if (auto state = impl->findStream(frame->hd.stream_id))
        {
            state->inPushPromise = false;
        }
        return 0;
    }

    if (frame->hd.type == NGHTTP2_HEADERS)
    {
        auto state = impl->findStream(frame->hd.stream_id);
        if (!state || state->completed)
        {
            return 0;
        }
        if (state->blockFinalStatus)
        {
            state->finalHeadersReceived = true;
            state->responseStarted = true;
        }
        const bool wasInterim = state->blockDiscarding;
        if (wasInterim &&
            ++state->interimBlockCount > kMaxInterimHeaderBlocks)
        {
            impl->failBadResponse(state);
            return 0;
        }
        state->blockFinalStatus = false;
        state->blockDiscarding = false;
        state->ambiguousBlock = false;
        if (wasInterim && !endStream)
        {
            state->headerCount = 0;
            state->headerBytes = 0;
        }
        if (endStream)
        {
            if (state->finalHeadersReceived)
            {
                impl->completeStream(state,
                                     ReqResult::Ok,
                                     impl->finalizeResponse(state));
            }
            else
            {
                impl->completeStream(state, ReqResult::BadResponse, nullptr);
            }
        }
        return 0;
    }

    if (frame->hd.type == NGHTTP2_DATA && endStream)
    {
        if (auto state = impl->findStream(frame->hd.stream_id);
            state && !state->completed)
        {
            if (state->finalHeadersReceived)
            {
                impl->completeStream(state,
                                     ReqResult::Ok,
                                     impl->finalizeResponse(state));
            }
            else
            {
                impl->completeStream(state, ReqResult::BadResponse, nullptr);
            }
        }
        return 0;
    }

    if (frame->hd.type == NGHTTP2_SETTINGS)
    {
        if ((frame->settings.hd.flags & NGHTTP2_FLAG_ACK) == 0)
        {
            bool changed = false;
            for (size_t i = 0; i < frame->settings.niv; ++i)
            {
                if (frame->settings.iv[i].settings_id ==
                    NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS)
                {
                    impl->serverMaxConcurrentStreams =
                        frame->settings.iv[i].value;
                    changed = true;
                }
            }
            if (changed && impl->clientCallbacks.onSettingsChanged)
            {
                auto cb = impl->clientCallbacks.onSettingsChanged;
                cb();
            }
        }
        return 0;
    }

    if (frame->hd.type == NGHTTP2_GOAWAY)
    {
        const int32_t lastStreamId = frame->goaway.last_stream_id;
        impl->goawayReceived = true;
        impl->goawayLastStreamId = lastStreamId;
        std::vector<std::shared_ptr<Http2ClientStreamState>> refused;
        for (auto &kv : impl->streams)
        {
            if (kv.first > lastStreamId && !kv.second->completed)
            {
                refused.push_back(kv.second);
            }
        }
        for (auto &state : refused)
        {
            impl->completeStream(state, ReqResult::NetworkFailure, nullptr);
        }
        if (impl->clientCallbacks.onGoAway)
        {
            auto cb = impl->clientCallbacks.onGoAway;
            cb(lastStreamId);
        }
        impl->requestFlush();
        return 0;
    }
    return 0;
}

int http2ClientOnInvalidFrameRecv(nghttp2_session *session,
                                  const nghttp2_frame *frame,
                                  int libErrorCode,
                                  void *userData)
{
    (void)session;
    (void)userData;
    LOG_TRACE << "nghttp2 client invalid frame type "
              << static_cast<int>(frame->hd.type) << " stream "
              << frame->hd.stream_id << " lib_error " << libErrorCode;
    return 0;
}

int http2ClientOnStreamClose(nghttp2_session *session,
                             int32_t streamId,
                             uint32_t errorCode,
                             void *userData)
{
    (void)session;
    auto *impl = static_cast<Http2ClientSession::Impl *>(userData);
    auto state = impl->findStream(streamId);
    if (!state || state->completed)
    {
        return 0;
    }
    if (state->reqHolder)
    {
        impl->releaseHolder(state->reqHolder.get());
    }
    ReqResult result;
    if (errorCode == NGHTTP2_NO_ERROR)
    {
        result = state->finalHeadersReceived ? ReqResult::Ok
                                             : ReqResult::NetworkFailure;
    }
    else if (errorCode == NGHTTP2_REFUSED_STREAM)
    {
        result = ReqResult::NetworkFailure;
    }
    else
    {
        result = state->responseStarted ? ReqResult::BadResponse
                                        : ReqResult::NetworkFailure;
    }
    impl->completeStream(state,
                         result,
                         result == ReqResult::Ok
                             ? impl->finalizeResponse(state)
                             : HttpResponseImplPtr{});
    return 0;
}

}

std::shared_ptr<drogon::Http2ClientSession> drogon::Http2ClientSession::create(
    const ultrantor::TcpConnectionPtr &conn,
    const std::string &authority)
{
    static constexpr uint32_t kInitialWindowSize = 1u << 20;
    auto sessionObj = std::make_shared<Http2ClientSession>();
    auto impl = std::make_shared<Impl>();
    impl->conn = conn;
    impl->self = sessionObj;
    impl->authority = authority;
    {
        auto &framework = HttpAppFrameworkImpl::instance();
        const size_t maxCount = framework.getClientMaxHeaderCount();
        impl->maxHeaderCount = maxCount ? maxCount : 100;
        const size_t maxBytes = framework.getClientMaxHeaderSectionSize();
        impl->maxHeaderBytes = maxBytes ? maxBytes : 64 * 1024;
    }
    sessionObj->impl_ = impl;

    if (nghttp2_session_callbacks_new(&impl->callbacks) != 0)
    {
        LOG_ERROR << "nghttp2_session_callbacks_new (client) failed";
        return nullptr;
    }
    nghttp2_session_callbacks_set_send_callback(
        impl->callbacks, &http2ClientSendCallback);
    nghttp2_session_callbacks_set_on_begin_headers_callback(
        impl->callbacks, &http2ClientOnBeginHeaders);
    nghttp2_session_callbacks_set_on_header_callback(
        impl->callbacks, &http2ClientOnHeader);
    nghttp2_session_callbacks_set_on_frame_recv_callback(
        impl->callbacks, &http2ClientOnFrameRecv);
    nghttp2_session_callbacks_set_on_invalid_frame_recv_callback(
        impl->callbacks, &http2ClientOnInvalidFrameRecv);
    nghttp2_session_callbacks_set_on_data_chunk_recv_callback(
        impl->callbacks, &http2ClientOnDataChunkRecv);
    nghttp2_session_callbacks_set_on_stream_close_callback(
        impl->callbacks, &http2ClientOnStreamClose);

    nghttp2_option *option = nullptr;
    if (nghttp2_option_new(&option) != 0)
    {
        LOG_ERROR << "nghttp2_option_new (client) failed";
        return nullptr;
    }
    nghttp2_option_set_no_auto_window_update(option, 1);
    const int rc = nghttp2_session_client_new3(
        &impl->session, impl->callbacks, impl.get(), option, nullptr);
    nghttp2_option_del(option);
    option = nullptr;
    if (rc != 0)
    {
        LOG_ERROR << "nghttp2_session_client_new3 failed: " << rc;
        return nullptr;
    }

    const nghttp2_settings_entry settings[] = {
        {NGHTTP2_SETTINGS_ENABLE_PUSH, 0},
        {NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE, kInitialWindowSize},
    };
    nghttp2_submit_settings(impl->session,
                            NGHTTP2_FLAG_NONE,
                            settings,
                            sizeof(settings) / sizeof(settings[0]));
    nghttp2_submit_window_update(impl->session,
                                 NGHTTP2_FLAG_NONE,
                                 0,
                                 static_cast<int32_t>(kInitialWindowSize));
    impl->flushWrites();
    return sessionObj;
}

drogon::Http2ClientSession::~Http2ClientSession() = default;

void drogon::Http2ClientSession::setCallbacks(Callbacks callbacks)
{
    if (impl_)
    {
        impl_->clientCallbacks = std::move(callbacks);
    }
}

void drogon::Http2ClientSession::setMaxBodySize(size_t maxBytes)
{
    if (impl_)
    {
        impl_->maxBodyBytes = maxBytes;
    }
}

bool drogon::Http2ClientSession::sendRequest(const HttpRequestPtr &req,
                                             double timeoutSeconds,
                                             int32_t *streamIdOut)
{
    return impl_ && impl_->submitRequest(req, timeoutSeconds, streamIdOut);
}

void drogon::Http2ClientSession::onMessage(ultrantor::MsgBuffer *buf)
{
    auto impl = impl_;
    if (!impl || impl->closed)
    {
        buf->retrieveAll();
        return;
    }
    size_t receivedTotal = 0;
    while (buf->readableBytes() > 0 && !impl->closed && impl->session)
    {
        impl->recvDepth++;
        const ssize_t consumed = nghttp2_session_mem_recv(
            impl->session,
            reinterpret_cast<const uint8_t *>(buf->peek()),
            buf->readableBytes());
        impl->recvDepth--;
        if (consumed < 0)
        {
            LOG_ERROR << "nghttp2_session_mem_recv (client) failed: "
                      << consumed << ", closing HTTP/2 connection";
            impl->closed = true;
            // Fail every in-flight stream now instead of waiting for the TCP
            // close callback (which a black-holing peer can delay
            // indefinitely); failStreamsAndNotify also disarms the timers.
            impl->failStreamsAndNotify(ReqResult::NetworkFailure);
            impl->destroySession();
            buf->retrieveAll();
            if (impl->conn && impl->conn->connected())
            {
                impl->conn->shutdown();
            }
            break;
        }
        if (consumed == 0)
        {
            break;
        }
        receivedTotal += static_cast<size_t>(consumed);
        buf->retrieve(static_cast<size_t>(consumed));
        if (impl->writePending ||
            (impl->session && nghttp2_session_want_write(impl->session)))
        {
            impl->flushWrites();
        }
    }
    if (receivedTotal > 0 && impl->clientCallbacks.onWireBytes)
    {
        impl->clientCallbacks.onWireBytes(0, receivedTotal);
    }
    if (!impl->closed && impl->session &&
        nghttp2_session_want_write(impl->session))
    {
        impl->flushWrites();
    }
    if (impl->goawayReceived && impl->streams.empty() &&
        !impl->goawayShutdownDone && impl->conn &&
        impl->conn->connected())
    {
        impl->goawayShutdownDone = true;
        impl->conn->shutdown();
    }
}

bool drogon::Http2ClientSession::cancelStream(int32_t streamId,
                                              ReqResult result)
{
    return impl_ && impl_->cancelStream(streamId, result);
}

std::vector<drogon::Http2ClientSession::DrainedStream>
drogon::Http2ClientSession::failAllStreams(ReqResult result)
{
    std::vector<DrainedStream> drained;
    if (!impl_)
    {
        return drained;
    }
    drained.reserve(impl_->streams.size());
    for (auto &kv : impl_->streams)
    {
        auto &state = kv.second;
        impl_->disarmTimer(state);
        DrainedStream entry;
        entry.streamId = kv.first;
        entry.result = result;
        entry.responseStarted = state->responseStarted;
        entry.streamedBytes = state->streamedBytes;
        drained.push_back(std::move(entry));
    }
    impl_->streams.clear();
    impl_->closed = true;
    impl_->destroySession();
    return drained;
}

void drogon::Http2ClientSession::onDisconnect()
{
    if (impl_)
    {
        impl_->closed = true;
        for (auto &kv : impl_->streams)
        {
            impl_->disarmTimer(kv.second);
        }
        impl_->streams.clear();
        impl_->destroySession();
    }
}

size_t drogon::Http2ClientSession::activeStreams() const
{
    return impl_ ? impl_->streams.size() : 0;
}

bool drogon::Http2ClientSession::canSubmit() const
{
    return impl_ && impl_->canSubmit();
}

bool drogon::Http2ClientSession::isUnavailable() const
{
    return !impl_ || impl_->closed || impl_->goawayReceived;
}

#else

namespace drogon
{
struct Http2ClientSession::Impl
{
};
}

std::shared_ptr<drogon::Http2ClientSession> drogon::Http2ClientSession::create(
    const ultrantor::TcpConnectionPtr &conn,
    const std::string &authority)
{
    (void)conn;
    (void)authority;
    static std::once_flag once;
    std::call_once(once, []() {
        LOG_ERROR << "HttpClient http2 enabled but drogon was built "
                     "without libnghttp2 (USE_HTTP2 undefined); HTTP/2 "
                     "connections will fail - rebuild with libnghttp2 or "
                     "leave setHttp2Enabled(false) to use HTTP/1.1 only";
    });
    return nullptr;
}

drogon::Http2ClientSession::~Http2ClientSession() = default;

void drogon::Http2ClientSession::setCallbacks(Callbacks callbacks)
{
    (void)callbacks;
}

void drogon::Http2ClientSession::setMaxBodySize(size_t maxBytes)
{
    (void)maxBytes;
}

bool drogon::Http2ClientSession::sendRequest(const HttpRequestPtr &req,
                                             double timeoutSeconds,
                                             int32_t *streamIdOut)
{
    (void)req;
    (void)timeoutSeconds;
    (void)streamIdOut;
    return false;
}

void drogon::Http2ClientSession::onMessage(ultrantor::MsgBuffer *buf)
{
    (void)buf;
}

bool drogon::Http2ClientSession::cancelStream(int32_t streamId,
                                              ReqResult result)
{
    (void)streamId;
    (void)result;
    return false;
}

std::vector<drogon::Http2ClientSession::DrainedStream>
drogon::Http2ClientSession::failAllStreams(ReqResult result)
{
    (void)result;
    return {};
}

void drogon::Http2ClientSession::onDisconnect()
{
}

size_t drogon::Http2ClientSession::activeStreams() const
{
    return 0;
}

bool drogon::Http2ClientSession::canSubmit() const
{
    return false;
}

bool drogon::Http2ClientSession::isUnavailable() const
{
    return true;
}

#endif
