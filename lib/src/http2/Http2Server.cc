#include "Http2Server.h"

#include "HttpAppFrameworkImpl.h"
#include "HttpRequestImpl.h"
#include "HttpResponseImpl.h"
#include "HttpServer.h"
#include <drogon/HttpResponse.h>
#include <drogon/utils/Utilities.h>
#include <trantor/utils/Logger.h>
#include <limits>
#include <mutex>

#ifdef USE_HTTP2
#include <nghttp2/nghttp2.h>
#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace drogon
{
// ---------------------------------------------------------------------------
// Internal per-session / per-stream state (loop-thread confined, see header).
// ---------------------------------------------------------------------------

struct Http2ResponseHolder
{
    enum class Kind
    {
        kEmpty,        // no body (HEAD, bodyless status, empty buffer)
        kBuffer,       // owned copy of a buffered body
        kFile,         // sendfile response, streamed from disk on demand
        kStreamCallback // pull-style HttpResponse streamCallback
    };
    Kind kind{Kind::kEmpty};
    // kBuffer state
    std::string body;
    size_t offset{0};
    // kFile state
    std::ifstream file;
    uint64_t remaining{0};
    // kStreamCallback state
    std::function<std::size_t(char *, std::size_t)> streamCallback;
    bool streamFinished{false};
    // Header name/value storage backing the nghttp2_nv array. Kept alive in
    // the stream state until nghttp2 closes the stream (nghttp2 copies the
    // pairs at submit time, but keeping them is harmless and simpler).
    std::vector<std::string> storage;
    std::vector<nghttp2_nv> nvs;
};

struct Http2StreamState
{
    int32_t streamId{0};
    HttpRequestImplPtr req;
    bool headersDone{false};
    bool trailers{false};
    bool endStream{false};
    bool dispatched{false};
    bool responded{false};
    bool isHead{false};
    bool methodSeen{false};
    bool pathSeen{false};
    bool badMethod{false};
    size_t headerCount{0};
    size_t headerBytes{0};
    bool hasError{false};
    HttpStatusCode errorStatus{k400BadRequest};
    bool discardBody{false};
    size_t windowPending{0};
    std::shared_ptr<Http2ResponseHolder> dataHolder;
};

struct Http2Session::Impl
{
    trantor::TcpConnectionPtr conn;
    nghttp2_session *session{nullptr};
    nghttp2_session_callbacks *callbacks{nullptr};
    std::weak_ptr<Http2Session> self;
    bool closed{false};
    int recvDepth{0};
    bool writePending{false};
    size_t sendProgress{0};
    size_t connWindowPending{0};
    std::unordered_map<int32_t, std::shared_ptr<Http2StreamState>> streams;

    ~Impl()
    {
        destroySession();
        if (callbacks)
        {
            nghttp2_session_callbacks_del(callbacks);
            callbacks = nullptr;
        }
    }

    // After nghttp2_session_del the library holds no pointers into our
    // stream/response holders, so they may be freed safely afterwards.
    void destroySession()
    {
        if (session)
        {
            nghttp2_session_del(session);
            session = nullptr;
        }
    }

    std::shared_ptr<Http2StreamState> findStream(int32_t streamId)
    {
        auto it = streams.find(streamId);
        return it == streams.end() ? nullptr : it->second;
    }

    void requestFlush()
    {
        writePending = true;
        if (recvDepth == 0)
        {
            flushWrites();
        }
    }

    // Loop thread only. Deferred while inside nghttp2_session_mem_recv:
    // submitting frames from callbacks is fine, but pumping the outbound
    // queue reentrantly from a recv callback is avoided by design.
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
                LOG_TRACE << "nghttp2 session_send stopped: " << rc;
                break;
            }
            if (sendProgress == before)
            {
                // No byte left the process (peer flow-control window
                // exhausted): want_write stays true, stop to avoid spinning.
                break;
            }
        }
    }

    void maybeFlushWindow(const std::shared_ptr<Http2StreamState> &state,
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
        if (state)
        {
            requestFlush();
        }
    }

    // Terminal (pre-dispatch) transport errors: 413 body cap, 431 header
    // cap, 400 malformed headers. Answered immediately with the framework
    // error handler response; any later DATA is consumed and discarded
    // (window still replenished) until END_STREAM. This mirrors the
    // HTTP/1.1 parser errors, which also bypass routing/advices.
    void respondError(const std::shared_ptr<Http2StreamState> &state)
    {
        if (state->responded || state->dispatched)
        {
            return;
        }
        state->discardBody = true;
        HttpResponsePtr resp;
        try
        {
            if (state->req)
            {
                resp = HttpAppFrameworkImpl::instance().getCustomErrorHandler()(
                    state->errorStatus, state->req);
            }
        }
        catch (...)
        {
            resp.reset();
        }
        if (!resp)
        {
            resp = HttpResponse::newHttpResponse(state->errorStatus,
                                                 CT_TEXT_HTML);
        }
        sendResponse(state, resp);
    }

    void setStreamError(const std::shared_ptr<Http2StreamState> &state,
                        HttpStatusCode code)
    {
        if (!state->hasError)
        {
            state->hasError = true;
            state->errorStatus = code;
        }
    }

    void finishStream(const std::shared_ptr<Http2StreamState> &state)
    {
        if (state->dispatched)
        {
            return;
        }
        state->dispatched = true;
        if (state->hasError)
        {
            state->dispatched = false;
            respondError(state);
            return;
        }
        auto &req = state->req;
        if (!req || !state->headersDone || !state->methodSeen ||
            !state->pathSeen || state->badMethod)
        {
            if (req)
            {
                setStreamError(state, k400BadRequest);
                state->dispatched = false;
                respondError(state);
            }
            return;
        }
        // Mirror the HTTP/1.1 chunked-completion behaviour: handlers expect
        // a content-length header once the body is fully buffered.
        if (req->getHeaderBy("content-length").empty() &&
            req->realContentLength() > 0)
        {
            req->addHeader("content-length",
                           std::to_string(req->realContentLength()));
        }
        maybeFlushWindow(state, true);

        auto selfPtr = self.lock();
        if (!selfPtr || closed)
        {
            return;
        }
        // Dispatch through the same routing/middleware/handler machinery as
        // HTTP/1.1 (HttpServer::onHttp2Request -> onHttpRequest). Note the
        // round-1 limitation: the body is fully buffered before dispatch,
        // so drogon request-stream handlers (enableRequestStream) are not
        // fed incrementally over HTTP/2; they receive a completed request.
        // True stream dispatch at HEADERS completion is a round-2 item.
        // The
        // wrapper in HttpServer.cc applies session-for-response,
        // pre-sending advices and response compression exactly like
        // HttpServer::handleResponse does for HTTP/1.1, then calls back
        // here; completions from other threads are marshalled to the loop.
        HttpInternalForwardHelper::forwardHttp2(
            req, [selfPtr, state](const HttpResponsePtr &response) {
                auto *loop = selfPtr->impl_->conn->getLoop();
                if (loop->isInLoopThread())
                {
                    selfPtr->impl_->sendResponse(state, response);
                }
                else
                {
                    auto respCopy = response;
                    loop->queueInLoop([selfPtr, state, respCopy]() {
                        if (!selfPtr->impl_->closed)
                        {
                            selfPtr->impl_->sendResponse(state, respCopy);
                        }
                    });
                }
            });
    }

    void sendResponse(const std::shared_ptr<Http2StreamState> &state,
                      const HttpResponsePtr &response)
    {
        if (closed || !session || !response)
        {
            return;
        }
        conn->getLoop()->assertInLoopThread();
        if (state->responded)
        {
            LOG_ERROR << "Sending more than 1 final response for HTTP/2 "
                         "stream "
                      << state->streamId << ", ignoring later response";
            return;
        }
        auto respImpl = static_cast<HttpResponseImpl *>(response.get());
        const int status = static_cast<int>(respImpl->statusCode());

        // 1xx interim headers (except 101): HEADERS without END_STREAM, the
        // stream stays open for the final response.
        if (status >= 100 && status < 200 &&
            status != static_cast<int>(k101SwitchingProtocols))
        {
            auto holder = std::make_shared<Http2ResponseHolder>();
            holder->storage.push_back(":status");
            holder->storage.push_back(std::to_string(status));
            nghttp2_nv nv{};
            nv.name = reinterpret_cast<uint8_t *>(holder->storage[0].data());
            nv.value = reinterpret_cast<uint8_t *>(holder->storage[1].data());
            nv.namelen = holder->storage[0].size();
            nv.valuelen = holder->storage[1].size();
            nv.flags = NGHTTP2_NV_FLAG_NONE;
            nghttp2_submit_headers(session,
                                   NGHTTP2_FLAG_NONE,
                                   state->streamId,
                                   nullptr,  // no priority spec (RFC 9113)
                                   &nv,
                                   1,
                                   nullptr);
            requestFlush();
            return;
        }

        // Round 1 TODO (exact hook): asyncStreamCallback responses
        // (HttpResponse::newAsyncStreamResponse) ride on
        // trantor::AsyncStream with HTTP/1.1 chunk framing inside
        // ResponseStream::send (HttpResponse.h). There is no pull interface
        // to adapt to an nghttp2 data source, so the stream is reset. A
        // round-2 implementation would queue pushed chunks and feed them
        // from the data-source read callback (kStreamCallback kind with an
        // internal chunk queue + NGHTTP2_ERR_DEFERRED when empty).
        if (respImpl->asyncStreamCallback() ||
            status == static_cast<int>(k101SwitchingProtocols))
        {
            LOG_ERROR << "HTTP/2 round 1: async-stream / 101 response not "
                         "supported on stream "
                      << state->streamId << ", resetting stream";
            state->responded = true;
            nghttp2_submit_rst_stream(session,
                                      NGHTTP2_FLAG_NONE,
                                      state->streamId,
                                      NGHTTP2_INTERNAL_ERROR);
            requestFlush();
            return;
        }

        HttpResponsePtr resp = response;
        auto *respPtr = respImpl;
        auto holder = std::make_shared<Http2ResponseHolder>();
        const bool bodyAllowed = respPtr->contentLengthIsAllowed();
        std::optional<size_t> knownLength;

        // --- choose the body source (before headers are built, so a file
        // open failure can still swap in a plain 500 response) ---
        if (!bodyAllowed || state->isHead)
        {
            holder->kind = Http2ResponseHolder::Kind::kEmpty;
            if (bodyAllowed && state->isHead)
            {
                // HEAD: advertise the length the equivalent GET would send,
                // but never read a file or invoke a stream callback.
                if (respPtr->streamCallback())
                {
                    knownLength.reset();
                }
                else if (!respPtr->sendfileName().empty())
                {
                    knownLength = fileBodyLength(respPtr);
                }
                else
                {
                    auto view = respPtr->getBody();
                    knownLength = view.size();
                }
            }
        }
        else if (respPtr->streamCallback())
        {
            holder->kind = Http2ResponseHolder::Kind::kStreamCallback;
            holder->streamCallback = respPtr->streamCallback();
        }
        else if (!respPtr->sendfileName().empty())
        {
            if (openSendfile(respPtr, *holder))
            {
                holder->kind = Http2ResponseHolder::Kind::kFile;
                knownLength = static_cast<size_t>(holder->remaining);
            }
            else
            {
                resp = HttpResponse::newHttpResponse(k500InternalServerError,
                                                     CT_TEXT_HTML);
                respPtr = static_cast<HttpResponseImpl *>(resp.get());
                holder->kind = Http2ResponseHolder::Kind::kEmpty;
            }
        }
        else
        {
            holder->kind = Http2ResponseHolder::Kind::kBuffer;
            auto view = respPtr->getBody();
            if (!view.empty())
            {
                holder->body.assign(view.data(), view.size());
            }
            knownLength = holder->body.size();
        }

        state->responded = true;
        buildResponseHeaders(state, respPtr, status, knownLength, *holder);
        state->dataHolder = holder;

        nghttp2_data_provider provider{};
        provider.source.ptr = holder.get();
        provider.read_callback = &readCallback;
        const int rc = nghttp2_submit_response(session,
                                               state->streamId,
                                               holder->nvs.data(),
                                               holder->nvs.size(),
                                               &provider);
        if (rc != 0)
        {
            LOG_TRACE << "nghttp2_submit_response failed on stream "
                      << state->streamId << ": " << rc;
        }
        requestFlush();
    }

    static std::optional<size_t> fileBodyLength(HttpResponseImpl *respPtr)
    {
        std::ifstream in(utils::toNativePath(respPtr->sendfileName()),
                         std::ifstream::binary | std::ifstream::ate);
        if (!in)
        {
            return std::nullopt;
        }
        const auto size = static_cast<uint64_t>(in.tellg());
        const uint64_t offset = respPtr->sendfileRange().first;
        if (offset > size)
        {
            return std::nullopt;
        }
        if (respPtr->sendfileRange().second != 0)
        {
            return static_cast<size_t>(
                (std::min)(uint64_t{respPtr->sendfileRange().second},
                           size - offset));
        }
        return static_cast<size_t>(size - offset);
    }

    bool openSendfile(HttpResponseImpl *respPtr, Http2ResponseHolder &holder)
    {
        holder.file.open(utils::toNativePath(respPtr->sendfileName()),
                         std::ifstream::binary);
        if (!holder.file)
        {
            return false;
        }
        holder.file.seekg(0, std::ifstream::end);
        const uint64_t size = static_cast<uint64_t>(holder.file.tellg());
        const uint64_t offset = respPtr->sendfileRange().first;
        if (offset > size)
        {
            holder.file.close();
            return false;
        }
        uint64_t remaining = size - offset;
        if (respPtr->sendfileRange().second != 0)
        {
            remaining = (std::min)(
                remaining, uint64_t{respPtr->sendfileRange().second});
        }
        holder.file.seekg(static_cast<std::streamoff>(offset),
                          std::ifstream::beg);
        if (!holder.file)
        {
            holder.file.close();
            return false;
        }
        holder.remaining = remaining;
        return true;
    }

    // Builds :status + headers mirroring HttpResponseImpl::makeHeaderString
    // / renderToBuffer, minus HTTP/1.1-only fields (RFC 9113 sec. 8.2.2:
    // no connection, transfer-encoding, keep-alive, upgrade, TE except
    // trailers). Exactly one set-cookie field per cookie.
    void buildResponseHeaders(const std::shared_ptr<Http2StreamState> &state,
                              HttpResponseImpl *respPtr,
                              int status,
                              const std::optional<size_t> &knownLength,
                              Http2ResponseHolder &holder)
    {
        (void)state;
        std::vector<std::pair<std::string, std::string>> pairs;
        pairs.emplace_back(":status", std::to_string(status));

        const auto &headers = respPtr->headers();
        const bool hasContentType = headers.find("content-type") != headers.end();
        const bool hasContentLength =
            headers.find("content-length") != headers.end();
        if (!hasContentType)
        {
            auto ct = respPtr->contentTypeString();
            if (!ct.empty())
            {
                pairs.emplace_back("content-type", std::move(ct));
            }
        }
        if (knownLength && !hasContentLength)
        {
            pairs.emplace_back("content-length", std::to_string(*knownLength));
        }

        static constexpr std::string_view kSkip[] = {
            "connection", "transfer-encoding", "keep-alive", "upgrade",
            "proxy-connection", "proxy-authorization", "te", "host",
            "content-length", "content-type",
        };
        for (const auto &kv : headers)
        {
            const std::string &name = kv.first;
            if (!name.empty() && name[0] == ':')
            {
                continue;
            }
            bool skip = false;
            for (auto s : kSkip)
            {
                if (name == s)
                {
                    skip = true;
                    break;
                }
            }
            if (!skip)
            {
                pairs.emplace_back(name, kv.second);
            }
        }
        // content-length/content-type supplied by the user as explicit
        // headers (passThrough style) are honoured verbatim once.
        if (hasContentLength)
        {
            pairs.emplace_back("content-length",
                               headers.at("content-length"));
        }
        if (hasContentType)
        {
            pairs.emplace_back("content-type", headers.at("content-type"));
        }

        for (const auto &kv : respPtr->cookies())
        {
            std::string line = kv.second.cookieString();
            static constexpr std::string_view kPrefix = "Set-Cookie: ";
            static constexpr std::string_view kCrlf = "\r\n";
            if (line.rfind(kPrefix, 0) == 0)
            {
                line.erase(0, kPrefix.size());
            }
            if (!line.empty() &&
                line.size() >= kCrlf.size() &&
                line.compare(line.size() - kCrlf.size(), kCrlf.size(), kCrlf) == 0)
            {
                line.resize(line.size() - kCrlf.size());
            }
            if (!line.empty())
            {
                pairs.emplace_back("set-cookie", std::move(line));
            }
        }

        auto &framework = HttpAppFrameworkImpl::instance();
        if (framework.sendServerHeader())
        {
            std::string value = framework.getServerHeaderString();
            while (!value.empty() &&
                   (value.back() == '\r' || value.back() == '\n'))
            {
                value.pop_back();
            }
            static constexpr std::string_view kPrefix = "server: ";
            if (value.rfind(kPrefix, 0) == 0)
            {
                value.erase(0, kPrefix.size());
            }
            if (!value.empty())
            {
                pairs.emplace_back("server", std::move(value));
            }
        }
        if (framework.sendDateHeader())
        {
            pairs.emplace_back("date",
                               utils::getHttpFullDateStr(trantor::Date::date()));
        }

        holder.storage.reserve(pairs.size() * 2);
        for (auto &p : pairs)
        {
            holder.storage.push_back(std::move(p.first));
            holder.storage.push_back(std::move(p.second));
        }
        holder.nvs.reserve(pairs.size());
        for (size_t i = 0; i + 1 < holder.storage.size(); i += 2)
        {
            nghttp2_nv nv{};
            nv.name = reinterpret_cast<uint8_t *>(holder.storage[i].data());
            nv.value =
                reinterpret_cast<uint8_t *>(holder.storage[i + 1].data());
            nv.namelen = holder.storage[i].size();
            nv.valuelen = holder.storage[i + 1].size();
            nv.flags = NGHTTP2_NV_FLAG_NONE;
            holder.nvs.push_back(nv);
        }
    }

    static ssize_t readCallback(nghttp2_session *session,
                                int32_t streamId,
                                uint8_t *buf,
                                size_t length,
                                uint32_t *dataFlags,
                                nghttp2_data_source *source,
                                void *userData)
    {
        (void)session;
        (void)streamId;
        (void)userData;
        auto *holder = static_cast<Http2ResponseHolder *>(source->ptr);
        *dataFlags = NGHTTP2_DATA_FLAG_NONE;
        switch (holder->kind)
        {
            case Http2ResponseHolder::Kind::kEmpty:
                *dataFlags |= NGHTTP2_DATA_FLAG_EOF;
                return 0;
            case Http2ResponseHolder::Kind::kBuffer:
            {
                if (holder->offset >= holder->body.size())
                {
                    *dataFlags |= NGHTTP2_DATA_FLAG_EOF;
                    return 0;
                }
                const size_t n = (std::min)(length,
                                            holder->body.size() - holder->offset);
                std::memcpy(buf, holder->body.data() + holder->offset, n);
                holder->offset += n;
                if (holder->offset >= holder->body.size())
                {
                    *dataFlags |= NGHTTP2_DATA_FLAG_EOF;
                }
                return static_cast<ssize_t>(n);
            }
            case Http2ResponseHolder::Kind::kFile:
            {
                if (holder->remaining == 0)
                {
                    *dataFlags |= NGHTTP2_DATA_FLAG_EOF;
                    return 0;
                }
                const size_t want =
                    length < holder->remaining
                        ? length
                        : static_cast<size_t>(holder->remaining);
                holder->file.read(reinterpret_cast<char *>(buf),
                                  static_cast<std::streamsize>(want));
                const auto got = static_cast<size_t>(holder->file.gcount());
                holder->remaining -= got;
                if (got == 0 || holder->remaining == 0)
                {
                    *dataFlags |= NGHTTP2_DATA_FLAG_EOF;
                }
                return static_cast<ssize_t>(got);
            }
            case Http2ResponseHolder::Kind::kStreamCallback:
            {
                if (holder->streamFinished || !holder->streamCallback)
                {
                    *dataFlags |= NGHTTP2_DATA_FLAG_EOF;
                    return 0;
                }
                size_t n = 0;
                try
                {
                    n = holder->streamCallback(reinterpret_cast<char *>(buf),
                                               length);
                }
                catch (...)
                {
                    return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
                }
                if (n == 0)
                {
                    holder->streamFinished = true;
                    // Mirror the HTTP/1.1 chunked sender cleanup call
                    // (HttpServer.cc chunkingCallback with a null buffer).
                    try
                    {
                        holder->streamCallback(nullptr, 0);
                    }
                    catch (...)
                    {
                    }
                    *dataFlags |= NGHTTP2_DATA_FLAG_EOF;
                    return 0;
                }
                if (n > length)
                {
                    n = length;
                }
                return static_cast<ssize_t>(n);
            }
        }
        *dataFlags |= NGHTTP2_DATA_FLAG_EOF;
        return 0;
    }
};

// ---------------------------------------------------------------------------
// nghttp2 callbacks (user_data is Impl*). None of them returns an error to
// nghttp2 except for the stream-callback data path: per-stream problems are
// answered with a response (respondError) to preserve 413/431 semantics.
// ---------------------------------------------------------------------------

ssize_t http2SendCallback(nghttp2_session *session,
                          const uint8_t *data,
                          size_t length,
                          int flags,
                          void *userData)
{
    (void)session;
    (void)flags;
    auto *impl = static_cast<Http2Session::Impl *>(userData);
    if (impl->closed || !impl->conn ||
        !impl->conn->connected())
    {
        return NGHTTP2_ERR_WOULDBLOCK;
    }
    impl->conn->send(static_cast<const void *>(data), length);
    impl->sendProgress += length;
    return static_cast<ssize_t>(length);
}

int http2OnBeginHeaders(nghttp2_session *session,
                        const nghttp2_frame *frame,
                        void *userData)
{
    (void)session;
    auto *impl = static_cast<Http2Session::Impl *>(userData);
    const int32_t streamId = frame->hd.stream_id;
    if (frame->hd.type != NGHTTP2_HEADERS ||
        frame->headers.cat != NGHTTP2_HCAT_REQUEST)
    {
        // Trailer fields (NGHTTP2_HCAT_HEADERS): mark the stream so its
        // fields are ignored. Drogon exposes no trailer API in round 1.
        if (auto state = impl->findStream(streamId))
        {
            state->trailers = true;
        }
        return 0;
    }
    auto state = std::make_shared<Http2StreamState>();
    state->streamId = streamId;
    auto req = std::make_shared<HttpRequestImpl>(impl->conn->getLoop());
    req->setPeerAddr(impl->conn->peerAddr());
    req->setLocalAddr(impl->conn->localAddr());
    req->setCreationDate(trantor::Date::date());
    req->setSecure(impl->conn->isSSLConnection());
    req->setPeerCertificate(impl->conn->peerCertificate());
    req->setConnectionPtr(impl->conn);
    // Round 1 presents HTTP/2 requests as HTTP/1.1-valid (Version has no
    // kHttp2 enumerator yet; see devlog). keepAlive stays true.
    req->setVersion(Version::kHttp11);
    state->req = std::move(req);
    impl->streams[streamId] = state;
    return 0;
}

int http2OnHeader(nghttp2_session *session,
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
    auto *impl = static_cast<Http2Session::Impl *>(userData);
    auto state = impl->findStream(frame->hd.stream_id);
    if (!state || state->trailers || state->hasError)
    {
        return 0;
    }
    auto &framework = HttpAppFrameworkImpl::instance();
    size_t maxCount = framework.getClientMaxHeaderCount();
    if (maxCount == 0)
    {
        maxCount = 100;
    }
    size_t maxBytes = framework.getClientMaxHeaderSectionSize();
    if (maxBytes == 0)
    {
        maxBytes = 64 * 1024;
    }
    ++state->headerCount;
    state->headerBytes += namelen + valuelen + 4;
    if (state->headerCount > maxCount || state->headerBytes > maxBytes)
    {
        impl->setStreamError(state, k431RequestHeaderFieldsTooLarge);
        return 0;
    }

    const std::string_view nameSv(reinterpret_cast<const char *>(name),
                                  namelen);
    const std::string_view valueSv(reinterpret_cast<const char *>(value),
                                   valuelen);
    auto &req = state->req;

    if (!nameSv.empty() && nameSv[0] == ':')
    {
        if (nameSv == ":method")
        {
            if (state->methodSeen ||
                !req->setMethod(valueSv.data(),
                                valueSv.data() + valueSv.size()))
            {
                // Unknown/extension methods cannot be represented by the
                // drogon HttpMethod enum in round 1.
                state->badMethod = true;
                impl->setStreamError(state, k400BadRequest);
            }
            state->methodSeen = true;
            state->isHead = (valueSv == "HEAD");
        }
        else if (nameSv == ":path")
        {
            if (state->pathSeen)
            {
                impl->setStreamError(state, k400BadRequest);
            }
            const size_t q = valueSv.find('?');
            if (q == std::string_view::npos)
            {
                req->setPath(valueSv.data(), valueSv.data() + valueSv.size());
            }
            else
            {
                req->setPath(valueSv.data(), valueSv.data() + q);
                req->setQuery(valueSv.data() + q + 1,
                              valueSv.data() + valueSv.size());
            }
            state->pathSeen = true;
        }
        else if (nameSv == ":authority")
        {
            if (!valueSv.empty())
            {
                req->addHeader("host", std::string(valueSv));
            }
        }
        else if (nameSv == ":scheme")
        {
            if (valueSv == "https")
            {
                req->setSecure(true);
            }
        }
        // Unknown pseudo-headers are ignored (nghttp2 already validated the
        // mandatory ones under HTTP messaging rules).
        return 0;
    }

    // Connection-specific fields are forbidden in HTTP/2 (RFC 9113 8.2.2);
    // nghttp2 normally rejects them as a stream error before this callback.
    if (nameSv == "connection" || nameSv == "transfer-encoding" ||
        nameSv == "keep-alive" || nameSv == "upgrade" ||
        nameSv == "proxy-connection" ||
        (nameSv == "te" && valueSv != "trailers"))
    {
        return 0;
    }

    // Route regular fields through the "name: value" overload so cookie
    // parsing, content-length bookkeeping and duplicate host/content-length
    // rejection match the HTTP/1.1 parser exactly.
    std::string line;
    line.reserve(namelen + 2 + valuelen);
    line.append(nameSv.data(), nameSv.size());
    line.append(": ");
    line.append(valueSv.data(), valueSv.size());
    if (!req->addHeader(std::string_view(line)))
    {
        impl->setStreamError(state, k400BadRequest);
    }
    return 0;
}

int http2OnDataChunkRecv(nghttp2_session *session,
                         uint8_t flags,
                         int32_t streamId,
                         const uint8_t *data,
                         size_t len,
                         void *userData)
{
    (void)session;
    (void)flags;
    auto *impl = static_cast<Http2Session::Impl *>(userData);
    auto state = impl->findStream(streamId);
    if (!state)
    {
        return 0;
    }
    // Flow-control accounting happens for consumed AND discarded bytes, so
    // an upload rejected with 413 never stalls the connection window.
    state->windowPending += len;
    impl->connWindowPending += len;
    impl->maybeFlushWindow(state, false);

    if (state->hasError || state->discardBody || state->dispatched)
    {
        return 0;
    }
    auto &req = state->req;
    const size_t maxBody =
        HttpAppFrameworkImpl::instance().getClientMaxBodySize();
    const size_t received = req->realContentLength();
    if (received > maxBody || len > maxBody - received)
    {
        impl->setStreamError(state, k413RequestEntityTooLarge);
        impl->respondError(state);
        return 0;
    }
    if (auto declared = req->getContentLengthHeaderValue();
        declared && received + len > *declared)
    {
        impl->setStreamError(state, k400BadRequest);
        impl->respondError(state);
        return 0;
    }
    if (len > 0 && !req->appendToBody(reinterpret_cast<const char *>(data), len))
    {
        impl->setStreamError(state, k500InternalServerError);
        impl->respondError(state);
    }
    return 0;
}

int http2OnFrameRecv(nghttp2_session *session,
                     const nghttp2_frame *frame,
                     void *userData)
{
    (void)session;
    auto *impl = static_cast<Http2Session::Impl *>(userData);
    const bool endStream = (frame->hd.flags & NGHTTP2_FLAG_END_STREAM) != 0;

    if (frame->hd.type == NGHTTP2_HEADERS)
    {
        auto state = impl->findStream(frame->hd.stream_id);
        if (!state || state->dispatched)
        {
            return 0;
        }
        if (state->trailers)
        {
            if (endStream)
            {
                impl->finishStream(state);
            }
            return 0;
        }
        state->headersDone = true;
        if (auto declared = state->req->getContentLengthHeaderValue();
            declared && *declared > 0)
        {
            // Same preallocation/spill decision as the HTTP/1.1 parser.
            if (!state->req->reserveBodySize(*declared))
            {
                impl->setStreamError(state, k500InternalServerError);
            }
        }
        if (state->hasError)
        {
            impl->respondError(state);
            return 0;
        }
        state->endStream = endStream;
        if (endStream)
        {
            impl->finishStream(state);
        }
        return 0;
    }

    if (frame->hd.type == NGHTTP2_DATA && endStream)
    {
        if (auto state = impl->findStream(frame->hd.stream_id))
        {
            state->endStream = true;
            impl->finishStream(state);
        }
        return 0;
    }

    if (frame->hd.type == NGHTTP2_SETTINGS)
    {
        // nghttp2 queues the SETTINGS ACK itself; nothing to do (the ACK is
        // flushed by requestFlush from the mem_recv loop).
        return 0;
    }
    return 0;
}

int http2OnInvalidFrameRecv(nghttp2_session *session,
                            const nghttp2_frame *frame,
                            int libErrorCode,
                            void *userData)
{
    (void)session;
    (void)userData;
    LOG_TRACE << "nghttp2 invalid frame type "
              << static_cast<int>(frame->hd.type) << " stream "
              << frame->hd.stream_id << " lib_error " << libErrorCode;
    return 0;
}

int http2OnStreamClose(nghttp2_session *session,
                       int32_t streamId,
                       uint32_t errorCode,
                       void *userData)
{
    (void)session;
    (void)errorCode;
    auto *impl = static_cast<Http2Session::Impl *>(userData);
    impl->streams.erase(streamId);
    return 0;
}

}  // namespace drogon

std::shared_ptr<drogon::Http2Session> drogon::Http2Session::create(
    const trantor::TcpConnectionPtr &conn)
{
    static constexpr uint32_t kInitialWindowSize = 1u << 20;
    auto sessionObj = std::make_shared<Http2Session>();
    auto impl = std::make_shared<Impl>();
    impl->conn = conn;
    impl->self = sessionObj;

    if (nghttp2_session_callbacks_new(&impl->callbacks) != 0)
    {
        LOG_ERROR << "nghttp2_session_callbacks_new failed";
        return nullptr;
    }
    nghttp2_session_callbacks_set_send_callback(impl->callbacks,
                                                &http2SendCallback);
    nghttp2_session_callbacks_set_on_begin_headers_callback(
        impl->callbacks, &http2OnBeginHeaders);
    nghttp2_session_callbacks_set_on_header_callback(impl->callbacks,
                                                     &http2OnHeader);
    nghttp2_session_callbacks_set_on_frame_recv_callback(
        impl->callbacks, &http2OnFrameRecv);
    nghttp2_session_callbacks_set_on_invalid_frame_recv_callback(
        impl->callbacks, &http2OnInvalidFrameRecv);
    nghttp2_session_callbacks_set_on_data_chunk_recv_callback(
        impl->callbacks, &http2OnDataChunkRecv);
    nghttp2_session_callbacks_set_on_stream_close_callback(
        impl->callbacks, &http2OnStreamClose);

    nghttp2_option *option = nullptr;
    if (nghttp2_option_new(&option) != 0)
    {
        LOG_ERROR << "nghttp2_option_new failed";
        return nullptr;
    }
    // Flow control is replenished manually (discarded oversize uploads must
    // keep consuming window without growing buffers without bound).
    nghttp2_option_set_no_auto_window_update(option, 1);
    const int rc = nghttp2_session_server_new3(
        &impl->session, impl->callbacks, impl.get(), option, nullptr);
    nghttp2_option_del(option);
    option = nullptr;
    if (rc != 0)
    {
        LOG_ERROR << "nghttp2_session_server_new3 failed: " << rc;
        return nullptr;
    }
    sessionObj->impl_ = impl;

    size_t maxStreams =
        HttpAppFrameworkImpl::instance().getHttp2MaxConcurrentStreams();
    if (maxStreams == 0)
    {
        maxStreams = 1;
    }
    // No nghttp2_option setter exists for the server-advertised
    // MAX_CONCURRENT_STREAMS (nghttp2_option_set_peer_max_concurrent_streams
    // is the opposite direction, for clients). It is a SETTINGS value.
    constexpr size_t kMaxStreamsCap =
        (std::numeric_limits<uint32_t>::max)();
    if (maxStreams > kMaxStreamsCap)
    {
        maxStreams = kMaxStreamsCap;
    }
    const nghttp2_settings_entry settings[] = {
        {NGHTTP2_SETTINGS_ENABLE_PUSH, 0},
        {NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS,
         static_cast<uint32_t>(maxStreams)},
        {NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE, kInitialWindowSize},
    };
    nghttp2_submit_settings(impl->session,
                            NGHTTP2_FLAG_NONE,
                            settings,
                            sizeof(settings) / sizeof(settings[0]));
    // Raise the connection-level window to match the stream-level one.
    nghttp2_submit_window_update(impl->session,
                                 NGHTTP2_FLAG_NONE,
                                 0,
                                 static_cast<int32_t>(kInitialWindowSize));
    impl->flushWrites();
    return sessionObj;
}

drogon::Http2Session::~Http2Session() = default;

void drogon::Http2Session::onMessage(trantor::MsgBuffer *buf)
{
    auto impl = impl_;
    if (!impl || impl->closed || !impl->session)
    {
        buf->retrieveAll();
        return;
    }
    while (buf->readableBytes() > 0 && !impl->closed)
    {
        impl->recvDepth++;
        const ssize_t consumed = nghttp2_session_mem_recv(
            impl->session,
            reinterpret_cast<const uint8_t *>(buf->peek()),
            buf->readableBytes());
        impl->recvDepth--;
        if (consumed < 0)
        {
            LOG_ERROR << "nghttp2_session_mem_recv failed: " << consumed
                      << ", closing HTTP/2 connection";
            impl->closed = true;
            impl->destroySession();
            impl->streams.clear();
            buf->retrieveAll();
            if (impl->conn && impl->conn->connected())
            {
                impl->conn->shutdown();
            }
            return;
        }
        if (consumed == 0)
        {
            break;
        }
        buf->retrieve(static_cast<size_t>(consumed));
        // want_write covers frames the library queued by itself during
        // mem_recv (SETTINGS/PING ACKs), which never touch writePending.
        if (impl->writePending ||
            (impl->session && nghttp2_session_want_write(impl->session)))
        {
            impl->flushWrites();
        }
    }
    if (!impl->closed && impl->session &&
        nghttp2_session_want_write(impl->session))
    {
        impl->flushWrites();
    }
}

void drogon::Http2Session::onDisconnect()
{
    if (impl_)
    {
        impl_->closed = true;
        // Destroy the nghttp2 session before dropping stream state so no
        // data-provider pointer can outlive its response holder. Handler
        // completions arriving later see closed==true and drop the reply.
        impl_->destroySession();
        impl_->streams.clear();
    }
}

#else  // !USE_HTTP2

namespace drogon
{
struct Http2Session::Impl
{
};
}  // namespace drogon

std::shared_ptr<drogon::Http2Session> drogon::Http2Session::create(
    const trantor::TcpConnectionPtr &conn)
{
    (void)conn;
    static std::once_flag once;
    std::call_once(once, []() {
        LOG_ERROR << "HttpAppFramework http2 enabled but drogon was built "
                     "without libnghttp2 (USE_HTTP2 undefined); HTTP/2 "
                     "connections fall back to the HTTP/1.1 path";
    });
    return nullptr;
}

drogon::Http2Session::~Http2Session() = default;

void drogon::Http2Session::onMessage(trantor::MsgBuffer *buf)
{
    (void)buf;
}

void drogon::Http2Session::onDisconnect()
{
}

#endif  // USE_HTTP2
