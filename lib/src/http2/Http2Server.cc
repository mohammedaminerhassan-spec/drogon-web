#include "Http2Server.h"

#include "../HttpAppFrameworkImpl.h"
#include "../HttpRequestImpl.h"
#include "../HttpResponseImpl.h"
#include "../HttpServer.h"
#include <drogon/HttpResponse.h>
#include <drogon/utils/Utilities.h>
#include <ultrantor/net/AsyncStream.h>
#include <ultrantor/net/EventLoop.h>
#include <ultrantor/utils/Logger.h>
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
struct Http2ResponseHolder
{
    enum class Kind
    {
        kEmpty,
        kBuffer,
        kFile,
        kStreamCallback,
        kAsyncStream
    };
    Kind kind{Kind::kEmpty};
    HttpResponsePtr keepAliveResp;
    std::string_view bodyView;
    std::string body;
    size_t offset{0};
    std::ifstream file;
    uint64_t remaining{0};
    std::function<std::size_t(char *, std::size_t)> streamCallback;
    bool streamFinished{false};
    std::mutex asyncMutex;
    std::string asyncPending;
    size_t asyncOffset{0};
    bool asyncClosed{false};
    // One contiguous block holding every header name and value of
    // this response. nghttp2_nv entries point into it and are fixed
    // up only after the block is fully built, so reallocation while
    // appending cannot dangle them. The pool retains the capacity.
    std::string headerArena;
    std::vector<nghttp2_nv> nvs;
};
class Http2AsyncStream final : public ultrantor::AsyncStream
{
  public:
    Http2AsyncStream(std::shared_ptr<Http2ResponseHolder> holder,
                     ultrantor::EventLoop *loop,
                     std::function<void()> wake)
        : holder_(std::move(holder)), loop_(loop), wake_(std::move(wake))
    {
    }

    bool send(const char *data, size_t len) override
    {
        static constexpr size_t kAsyncPendingCap = 16u << 20;
        {
            std::lock_guard<std::mutex> lock(holder_->asyncMutex);
            if (holder_->asyncClosed)
                return false;
            if (holder_->asyncPending.size() - holder_->asyncOffset + len >
                kAsyncPendingCap)
                return false;
            holder_->asyncPending.append(data, len);
        }
        wakeLoop();
        return true;
    }

    std::size_t pendingBytes() const override
    {
        std::lock_guard<std::mutex> lock(holder_->asyncMutex);
        return holder_->asyncPending.size() - holder_->asyncOffset;
    }

    void close() override
    {
        {
            std::lock_guard<std::mutex> lock(holder_->asyncMutex);
            holder_->asyncClosed = true;
        }
        wakeLoop();
    }

  private:
    void wakeLoop()
    {
        if (!wake_)
            return;
        if (loop_)
            loop_->runInLoop(wake_);
        else
            wake_();
    }

    std::shared_ptr<Http2ResponseHolder> holder_;
    ultrantor::EventLoop *loop_;
    std::function<void()> wake_;
};

struct Http2StreamState
{
    int32_t streamId{0};
    HttpRequestImplPtr req;
    bool headersDone{false};
    bool trailers{false};
    bool dispatched{false};
    bool responded{false};
    bool isHead{false};
    bool methodSeen{false};
    bool pathSeen{false};
    bool authoritySeen{false};
    bool badMethod{false};
    size_t bodyBytesStored{0};
    bool streamClosed{false};
    size_t retainedBytes{0};
    std::string coalesce;
    std::string headerScratch;
    ultrantor::TimerId deadlineTimerId{ultrantor::InvalidTimerId};
    bool deadlineArmed{false};
    uint64_t deadlineGeneration{0};
    size_t headerCount{0};
    size_t headerBytes{0};
    bool hasError{false};
    HttpStatusCode errorStatus{k400BadRequest};
    bool discardBody{false};
    size_t windowPending{0};
    std::shared_ptr<Http2ResponseHolder> dataHolder;
};

struct Http2Session::Impl : public std::enable_shared_from_this<Impl>
{
    ultrantor::TcpConnectionPtr conn;
    nghttp2_session *session{nullptr};
    nghttp2_session_callbacks *callbacks{nullptr};
    std::weak_ptr<Http2Session> self;
    bool closed{false};
    int recvDepth{0};
    bool writePending{false};
    bool flushing{false};
    bool teardownPending{false};
    bool blockedOnSend{false};
    bool blockedRetryArmed{false};
    ultrantor::TimerId blockedTimerId{ultrantor::InvalidTimerId};
    size_t sendProgress{0};
    size_t connWindowPending{0};
    size_t maxConcurrentStreams{100};
    size_t aggregateCapBytes{0};
    size_t aggregateBodyBytes{0};
    int32_t lastStreamIdSeen{0};
    bool peerGoawayReceived{false};
    uint64_t nextDeadlineGeneration{0};
    std::unordered_map<int32_t, std::shared_ptr<Http2StreamState>> streams;
    static constexpr size_t kStreamPoolCap = 128;
    static constexpr size_t kHolderPoolCap = 128;
    static constexpr size_t kHolderPoolRetainedCap = 16 * 1024 * 1024;
    static constexpr size_t kCoalesceBatchBytes = 64 * 1024;
    std::vector<Http2StreamState *> streamPool;
    std::vector<Http2ResponseHolder *> holderPool;
    size_t pooledHolderBytes{0};
    size_t pooledStreamBytes{0};
    bool poolClosed{false};
    size_t retainedBytes{0};
    size_t effectiveRetainedBudget{0};
    size_t maxMemoryBodySizeCached{64 * 1024};
    uint64_t budgetExceeds{0};

    ~Impl()
    {
        for (auto *p : streamPool)
            delete p;
        streamPool.clear();
        for (auto *p : holderPool)
            delete p;
        holderPool.clear();
        pooledHolderBytes = 0;
        pooledStreamBytes = 0;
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
    }

    std::shared_ptr<Http2StreamState> findStream(int32_t streamId)
    {
        auto it = streams.find(streamId);
        return it == streams.end() ? nullptr : it->second;
    }
    // Combined retained bytes of both object pools. The ceiling is
    // the same 16 MiB default as the derived retained budget, lowered
    // further when an explicit retained budget is configured, so pool
    // retention honors that budget instead of sitting outside it.
    size_t poolRetainedCap() const
    {
        size_t cap = kHolderPoolRetainedCap;
        if (effectiveRetainedBudget > 0 && effectiveRetainedBudget < cap)
            cap = effectiveRetainedBudget;
        return cap;
    }
    size_t pooledBytes() const
    {
        return pooledHolderBytes + pooledStreamBytes;
    }
    static size_t streamRetainedBytes(const Http2StreamState *p)
    {
        return p->coalesce.capacity() + p->headerScratch.capacity();
    }

    std::shared_ptr<Http2StreamState> acquireStreamState()
    {
        Http2StreamState *raw = nullptr;
        if (!streamPool.empty())
        {
            raw = streamPool.back();
            streamPool.pop_back();
            const size_t retained = streamRetainedBytes(raw);
            pooledStreamBytes = pooledStreamBytes >= retained
                                    ? pooledStreamBytes - retained
                                    : 0;
        }
        else
        {
            raw = new Http2StreamState();
        }
        auto deleter = [weakSelf = weak_from_this()](
                           Http2StreamState *p) {
            if (auto impl = weakSelf.lock())
            {
                impl->releaseStreamState(p);
            }
            else
            {
                delete p;
            }
        };
        return std::shared_ptr<Http2StreamState>(raw, deleter);
    }

    void releaseStreamState(Http2StreamState *p)
    {
        if (poolClosed || !p->streamClosed ||
            streamPool.size() >= kStreamPoolCap)
        {
            delete p;
            return;
        }
        resetStreamState(p);
        const size_t bytes = streamRetainedBytes(p);
        if (pooledBytes() + bytes > poolRetainedCap())
        {
            delete p;
            return;
        }
        pooledStreamBytes += bytes;
        streamPool.push_back(p);
    }
    void resetStreamState(Http2StreamState *p)
    {
        disarmStreamDeadline(p);
        p->deadlineGeneration = ++nextDeadlineGeneration;
        p->streamId = 0;
        p->streamClosed = false;
        p->headersDone = false;
        p->trailers = false;
        p->dispatched = false;
        p->responded = false;
        p->isHead = false;
        p->methodSeen = false;
        p->pathSeen = false;
        p->authoritySeen = false;
        p->badMethod = false;
        p->hasError = false;
        p->errorStatus = k400BadRequest;
        p->discardBody = false;
        p->headerCount = 0;
        p->headerBytes = 0;
        p->windowPending = 0;
        p->bodyBytesStored = 0;
        p->retainedBytes = 0;
        p->coalesce.clear();
        p->headerScratch.clear();
        if (p->coalesce.capacity() > 128 * 1024)
        {
            std::string{}.swap(p->coalesce);
        }
        if (p->headerScratch.capacity() > 128 * 1024)
        {
            std::string{}.swap(p->headerScratch);
        }
        p->dataHolder.reset();
        p->req.reset();
    }

    std::shared_ptr<Http2ResponseHolder> acquireResponseHolder()
    {
        Http2ResponseHolder *raw = nullptr;
        if (!holderPool.empty())
        {
            raw = holderPool.back();
            holderPool.pop_back();
            const size_t pooledBytes = holderRetainedBytes(raw);
            pooledHolderBytes = pooledHolderBytes >= pooledBytes
                                    ? pooledHolderBytes - pooledBytes
                                    : 0;
        }
        else
        {
            raw = new Http2ResponseHolder();
        }
        auto deleter = [weakSelf = weak_from_this()](
                           Http2ResponseHolder *p) {
            if (auto impl = weakSelf.lock())
            {
                impl->releaseResponseHolder(p);
            }
            else
            {
                delete p;
            }
        };
        return std::shared_ptr<Http2ResponseHolder>(raw, deleter);
    }

    static size_t holderRetainedBytes(const Http2ResponseHolder *p)
    {
        return p->body.capacity() + p->asyncPending.capacity() +
               p->headerArena.capacity();
    }

    void releaseResponseHolder(Http2ResponseHolder *p)
    {
        if (poolClosed)
        {
            delete p;
            return;
        }
        p->kind = Http2ResponseHolder::Kind::kEmpty;
        p->keepAliveResp.reset();
        p->bodyView = std::string_view{};
        p->body.clear();
        if (p->body.capacity() > 256 * 1024)
        {
            std::string{}.swap(p->body);
        }
        p->offset = 0;
        if (p->file.is_open())
        {
            p->file.close();
        }
        p->remaining = 0;
        p->streamCallback = {};
        p->streamFinished = false;
        {
            std::lock_guard<std::mutex> lock(p->asyncMutex);
            p->asyncPending.clear();
            p->asyncOffset = 0;
            p->asyncClosed = false;
            if (p->asyncPending.capacity() > 256 * 1024)
            {
                std::string{}.swap(p->asyncPending);
            }
        }
        p->headerArena.clear();
        if (p->headerArena.capacity() > 256 * 1024)
        {
            std::string{}.swap(p->headerArena);
        }
        p->nvs.clear();
        const size_t bytes = holderRetainedBytes(p);
        if (holderPool.size() < kHolderPoolCap &&
            pooledBytes() + bytes <= poolRetainedCap())
        {
            pooledHolderBytes += bytes;
            holderPool.push_back(p);
        }
        else
        {
            delete p;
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
    void resumeAsyncStream(int32_t streamId)
    {
        if (closed || !session)
            return;
        nghttp2_session_resume_data(session, streamId);
        requestFlush();
    }

    void disarmStreamDeadline(Http2StreamState *state)
    {
        if (state->deadlineArmed)
        {
            if (conn)
            {
                conn->getLoop()->invalidateTimer(state->deadlineTimerId);
            }
            state->deadlineArmed = false;
            state->deadlineTimerId = ultrantor::InvalidTimerId;
        }
    }
    void armStreamDeadline(const std::shared_ptr<Http2StreamState> &state)
    {
        const size_t timeout =
            HttpAppFrameworkImpl::instance().getRequestDeadlineTimeout();
        if (timeout == 0 || !conn)
        {
            return;
        }
        const uint64_t generation = ++nextDeadlineGeneration;
        state->deadlineGeneration = generation;
        const int32_t streamId = state->streamId;
        state->deadlineTimerId = conn->getLoop()->runAfter(
            static_cast<double>(timeout),
            [weakSelf = self, streamId, generation]() {
                if (auto sessionPtr = weakSelf.lock())
                {
                    sessionPtr->impl_->onStreamDeadline(streamId, generation);
                }
            });
        state->deadlineArmed = true;
    }

    void onStreamDeadline(int32_t streamId, uint64_t generation)
    {
        auto state = findStream(streamId);
        if (!state || state->dispatched ||
            state->deadlineGeneration != generation)
        {
            return;
        }
        state->deadlineArmed = false;
        state->deadlineTimerId = ultrantor::InvalidTimerId;
        LOG_TRACE << "HTTP/2 stream " << streamId
                  << " request deadline exceeded";
        setStreamError(state, k408RequestTimeout);
        respondError(state);
        if (session && !closed)
        {
            nghttp2_submit_rst_stream(session,
                                      NGHTTP2_FLAG_NONE,
                                      streamId,
                                      NGHTTP2_CANCEL);
            requestFlush();
        }
    }

    void doTeardown()
    {
        poolClosed = true;
        for (auto &kv : streams)
        {
            disarmStreamDeadline(kv.second.get());
        }
        streams.clear();
        for (auto *p : streamPool)
            delete p;
        streamPool.clear();
        for (auto *p : holderPool)
            delete p;
        holderPool.clear();
        pooledHolderBytes = 0;
        pooledStreamBytes = 0;
        retainedBytes = 0;
        aggregateBodyBytes = 0;
        if (blockedRetryArmed)
        {
            if (conn)
            {
                conn->getLoop()->invalidateTimer(blockedTimerId);
            }
            blockedRetryArmed = false;
            blockedTimerId = ultrantor::InvalidTimerId;
        }
        destroySession();
    }
    void beginTeardown()
    {
        closed = true;
        if (flushing || recvDepth > 0)
        {
            teardownPending = true;
            writePending = true;
            return;
        }
        doTeardown();
    }

    void armBlockedRetry()
    {
        if (blockedRetryArmed || closed || !conn)
        {
            return;
        }
        blockedRetryArmed = true;
        blockedTimerId = conn->getLoop()->runAfter(
            0.01, [weakSelf = self]() {
                if (auto sessionPtr = weakSelf.lock())
                {
                    auto *impl = sessionPtr->impl_.get();
                    impl->blockedRetryArmed = false;
                    impl->blockedTimerId = ultrantor::InvalidTimerId;
                    impl->flushWrites();
                }
            });
    }
    void flushWrites(size_t budget = (std::numeric_limits<size_t>::max)())
    {
        if (teardownPending && !flushing && recvDepth == 0)
        {
            teardownPending = false;
            doTeardown();
            return;
        }
        if (closed || !session || recvDepth > 0)
        {
            writePending = true;
            return;
        }
        if (flushing)
        {
            writePending = true;
            return;
        }
        flushing = true;
        writePending = false;
        blockedOnSend = false;
        const size_t sentBefore = sendProgress;
        while (nghttp2_session_want_write(session))
        {
            if (sendProgress - sentBefore >= budget)
            {
                break;
            }
            const size_t before = sendProgress;
            const int rc = nghttp2_session_send(session);
            if (rc != 0)
            {
                LOG_TRACE << "nghttp2 session_send stopped: " << rc;
                break;
            }
            if (sendProgress == before)
            {
                break;
            }
        }
        flushing = false;
        if (teardownPending)
        {
            teardownPending = false;
            doTeardown();
            return;
        }
        if (blockedOnSend)
        {
            armBlockedRetry();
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
    bool flushCoalesce(const std::shared_ptr<Http2StreamState> &state)
    {
        if (state->coalesce.empty())
        {
            return true;
        }
        const bool ok = state->req->appendToBody(state->coalesce.data(),
                                                 state->coalesce.size());
        state->coalesce.clear();
        if (!ok)
        {
            setStreamError(state, k500InternalServerError);
        }
        return ok;
    }
    void respondError(const std::shared_ptr<Http2StreamState> &state)
    {
        if (state->responded || state->dispatched)
        {
            return;
        }
        state->discardBody = true;
        state->coalesce.clear();
        state->headerScratch.clear();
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
        disarmStreamDeadline(state.get());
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
        if (!flushCoalesce(state))
        {
            state->dispatched = false;
            respondError(state);
            return;
        }
        state->headerScratch.clear();
        state->coalesce.clear();
        auto &req = state->req;
        if (!req || !state->headersDone || !state->methodSeen ||
            !state->pathSeen || state->badMethod || !state->authoritySeen ||
            req->getHeaderBy("host").empty())
        {
            if (req)
            {
                setStreamError(state, k400BadRequest);
                state->dispatched = false;
                respondError(state);
            }
            return;
        }
        if (auto declared = req->getContentLengthHeaderValue();
            declared && req->realContentLength() != *declared)
        {
            setStreamError(state, k400BadRequest);
            state->dispatched = false;
            respondError(state);
            return;
        }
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
        if (status >= 100 && status < 200 &&
            status != static_cast<int>(k101SwitchingProtocols))
        {
            auto holder = acquireResponseHolder();
            auto &arena = holder->headerArena;
            const size_t nameOff = arena.size();
            arena.append(":status");
            const std::string statusStr = std::to_string(status);
            const size_t valueOff = arena.size();
            arena.append(statusStr);
            nghttp2_nv nv{};
            nv.name =
                reinterpret_cast<uint8_t *>(arena.data() + nameOff);
            nv.value =
                reinterpret_cast<uint8_t *>(arena.data() + valueOff);
            nv.namelen = 7;
            nv.valuelen = statusStr.size();
            nv.flags = NGHTTP2_NV_FLAG_NONE;
            nghttp2_submit_headers(session,
                                   NGHTTP2_FLAG_NONE,
                                   state->streamId,
                                   nullptr,
                                   &nv,
                                   1,
                                   nullptr);
            requestFlush();
            return;
        }
        if (status == static_cast<int>(k101SwitchingProtocols))
        {
            LOG_ERROR << "HTTP/2: 101 response not supported on stream "
                      << state->streamId << ", resetting stream";
            state->responded = true;
            nghttp2_submit_rst_stream(session,
                                      NGHTTP2_FLAG_NONE,
                                      state->streamId,
                                      NGHTTP2_INTERNAL_ERROR);
            requestFlush();
            return;
        }
        if (respImpl->asyncStreamCallback() && !state->isHead &&
            respImpl->contentLengthIsAllowed())
        {
            auto holder = acquireResponseHolder();
            holder->kind = Http2ResponseHolder::Kind::kAsyncStream;
            state->responded = true;
            buildResponseHeaders(state,
                                 respImpl,
                                 status,
                                 std::nullopt,
                                 *holder);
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
                LOG_TRACE << "nghttp2_submit_response (async) failed on "
                             "stream "
                          << state->streamId << ": " << rc << ", resetting";
                nghttp2_submit_rst_stream(session,
                                          NGHTTP2_FLAG_NONE,
                                          state->streamId,
                                          NGHTTP2_INTERNAL_ERROR);
                requestFlush();
                return;
            }
            const int32_t streamId = state->streamId;
            auto wake = [weakSelf = weak_from_this(), streamId]() {
                if (auto impl = weakSelf.lock())
                    impl->resumeAsyncStream(streamId);
            };
            auto responseStream = std::make_unique<ResponseStream>(
                std::make_unique<Http2AsyncStream>(holder,
                                                   conn->getLoop(),
                                                   std::move(wake)));
            responseStream->setRawMode(true);
            respImpl->asyncStreamCallback()(std::move(responseStream));
            requestFlush();
            return;
        }

        HttpResponsePtr resp = response;
        auto *respPtr = respImpl;
        auto holder = acquireResponseHolder();
        const bool bodyAllowed = respPtr->contentLengthIsAllowed();
        std::optional<size_t> knownLength;
        if (!bodyAllowed || state->isHead)
        {
            holder->kind = Http2ResponseHolder::Kind::kEmpty;
            if (bodyAllowed && state->isHead)
            {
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
            holder->keepAliveResp = resp;
            holder->bodyView = respPtr->getBody();
            knownLength = holder->bodyView.size();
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
                      << state->streamId << ": " << rc << ", resetting";
            nghttp2_submit_rst_stream(session,
                                      NGHTTP2_FLAG_NONE,
                                      state->streamId,
                                      NGHTTP2_INTERNAL_ERROR);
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
    void buildResponseHeaders(const std::shared_ptr<Http2StreamState> &state,
                              HttpResponseImpl *respPtr,
                              int status,
                              const std::optional<size_t> &knownLength,
                              Http2ResponseHolder &holder)
    {
        (void)state;
        auto &arena = holder.headerArena;
        struct FieldRef
        {
            size_t nameOff{0};
            size_t nameLen{0};
            size_t valueOff{0};
            size_t valueLen{0};
        };
        std::vector<FieldRef> fields;
        const auto &headers = respPtr->headers();
        fields.reserve(headers.size() + respPtr->cookies().size() + 4);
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
        appendField(":status", std::to_string(status));
        const bool hasContentType = headers.find("content-type") != headers.end();
        const bool hasContentLength =
            headers.find("content-length") != headers.end();
        if (!hasContentType)
        {
            auto ct = respPtr->contentTypeString();
            if (!ct.empty())
            {
                appendField("content-type", ct);
            }
        }
        if (knownLength && !hasContentLength)
        {
            appendField("content-length", std::to_string(*knownLength));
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
                appendField(name, kv.second);
            }
        }
        if (hasContentLength)
        {
            appendField("content-length", headers.at("content-length"));
        }
        if (hasContentType)
        {
            appendField("content-type", headers.at("content-type"));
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
                appendField("set-cookie", line);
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
                appendField("server", value);
            }
        }
        if (framework.sendDateHeader())
        {
            appendField("date",
                        utils::getHttpFullDateStr(ultrantor::Date::date()));
        }

        // Fix up nv pointers only now that the arena will not grow
        // again for this response.
        holder.nvs.reserve(fields.size());
        for (const auto &field : fields)
        {
            nghttp2_nv nv{};
            nv.name =
                reinterpret_cast<uint8_t *>(arena.data() + field.nameOff);
            nv.value =
                reinterpret_cast<uint8_t *>(arena.data() + field.valueOff);
            nv.namelen = field.nameLen;
            nv.valuelen = field.valueLen;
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
                if (holder->offset >= holder->bodyView.size())
                {
                    *dataFlags |= NGHTTP2_DATA_FLAG_EOF;
                    return 0;
                }
                const size_t n =
                    (std::min)(length, holder->bodyView.size() - holder->offset);
                std::memcpy(buf, holder->bodyView.data() + holder->offset, n);
                holder->offset += n;
                if (holder->offset >= holder->bodyView.size())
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
            case Http2ResponseHolder::Kind::kAsyncStream:
            {
                std::lock_guard<std::mutex> lock(holder->asyncMutex);
                if (holder->asyncOffset < holder->asyncPending.size())
                {
                    const size_t n =
                        (std::min)(length,
                                   holder->asyncPending.size() -
                                       holder->asyncOffset);
                    std::memcpy(buf,
                                holder->asyncPending.data() +
                                    holder->asyncOffset,
                                n);
                    holder->asyncOffset += n;
                    if (holder->asyncOffset >=
                        holder->asyncPending.size())
                    {
                        holder->asyncPending.clear();
                        holder->asyncOffset = 0;
                        if (holder->asyncClosed)
                            *dataFlags |= NGHTTP2_DATA_FLAG_EOF;
                    }
                    return static_cast<ssize_t>(n);
                }
                if (holder->asyncClosed)
                {
                    *dataFlags |= NGHTTP2_DATA_FLAG_EOF;
                    return 0;
                }
                return NGHTTP2_ERR_DEFERRED;
            }
        }
        *dataFlags |= NGHTTP2_DATA_FLAG_EOF;
        return 0;
    }
};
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
    static constexpr size_t kQueuedBlockThreshold = 8 * 1024 * 1024;
    const size_t sentTotal = impl->conn->bytesSent();
    const size_t queuedEstimate =
        impl->sendProgress > sentTotal ? impl->sendProgress - sentTotal : 0;
    if (queuedEstimate > kQueuedBlockThreshold)
    {
        impl->blockedOnSend = true;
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
        if (auto state = impl->findStream(streamId))
        {
            state->trailers = true;
        }
        return 0;
    }
    if (impl->retainedBytes >= impl->effectiveRetainedBudget &&
        impl->effectiveRetainedBudget != 0)
    {
        ++impl->budgetExceeds;
        LOG_WARN << "HTTP/2 retained-bytes budget exceeded at stream "
                 << streamId << " retained=" << impl->retainedBytes
                 << " budget=" << impl->effectiveRetainedBudget
                 << " count=" << impl->budgetExceeds;
        nghttp2_submit_rst_stream(session,
                                  NGHTTP2_FLAG_NONE,
                                  streamId,
                                  NGHTTP2_REFUSED_STREAM);
        return 0;
    }
    if (impl->peerGoawayReceived ||
        impl->streams.size() >= impl->maxConcurrentStreams)
    {
        LOG_TRACE << "HTTP/2 refusing new stream " << streamId
                  << " (active=" << impl->streams.size() << ")";
        nghttp2_submit_rst_stream(session,
                                  NGHTTP2_FLAG_NONE,
                                  streamId,
                                  NGHTTP2_REFUSED_STREAM);
        return 0;
    }
    auto state = impl->acquireStreamState();
    state->streamId = streamId;
    auto req = std::make_shared<HttpRequestImpl>(impl->conn->getLoop());
    req->setPeerAddr(impl->conn->peerAddr());
    req->setLocalAddr(impl->conn->localAddr());
    req->setCreationDate(ultrantor::Date::date());
    req->setSecure(impl->conn->isSSLConnection());
    req->setPeerCertificate(impl->conn->peerCertificate());
    req->setConnectionPtr(impl->conn);
    req->setVersion(Version::kHttp11);
    state->req = std::move(req);
    impl->streams[streamId] = state;
    impl->armStreamDeadline(state);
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
    if (!state || state->hasError)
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
    if (state->trailers)
    {
        return 0;
    }
    {
        const size_t fieldCost = namelen + valuelen + 4;
        if (impl->effectiveRetainedBudget != 0 &&
            (impl->retainedBytes > impl->effectiveRetainedBudget ||
             fieldCost >
                 impl->effectiveRetainedBudget - impl->retainedBytes))
        {
            ++impl->budgetExceeds;
            LOG_WARN << "HTTP/2 retained-bytes budget exceeded at header "
                        "stream "
                     << frame->hd.stream_id
                     << " retained=" << impl->retainedBytes
                     << " budget=" << impl->effectiveRetainedBudget
                     << " count=" << impl->budgetExceeds;
            impl->setStreamError(state, k431RequestHeaderFieldsTooLarge);
            return 0;
        }
        impl->retainedBytes += fieldCost;
        state->retainedBytes += fieldCost;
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
                state->badMethod = true;
                impl->setStreamError(state, k400BadRequest);
            }
            state->methodSeen = true;
            state->isHead = (valueSv == "HEAD");
        }
        else if (nameSv == ":path")
        {
            for (const unsigned char c : valueSv)
            {
                if (c < 0x20 || c == 0x7F)
                {
                    impl->setStreamError(state, k400BadRequest);
                    state->pathSeen = true;
                    return 0;
                }
            }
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
            if (state->authoritySeen || valueSv.empty())
            {
                impl->setStreamError(state, k400BadRequest);
            }
            else
            {
                state->authoritySeen = true;
                // Ingest through the arena-backed view path like
                // every other header on this stream, instead of the
                // materializing overload (which forced the whole
                // header map into existence on the first field).
                // Duplicate or invalid host values return false and
                // are rejected with 400, matching the HTTP/1 view
                // path duplicate-host rule.
                auto &line = state->headerScratch;
                line.clear();
                line.reserve(6 + valueSv.size());
                line.append("host: ");
                line.append(valueSv.data(), valueSv.size());
                if (!req->addHeader(std::string_view(line)))
                {
                    impl->setStreamError(state, k400BadRequest);
                }
            }
        }
        else if (nameSv == ":scheme")
        {
        }
        return 0;
    }
    if (nameSv == "connection" || nameSv == "transfer-encoding" ||
        nameSv == "keep-alive" || nameSv == "upgrade" ||
        nameSv == "proxy-connection" ||
        (nameSv == "te" && valueSv != "trailers"))
    {
        return 0;
    }
    auto &line = state->headerScratch;
    line.clear();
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
    const size_t received = req->realContentLength() + state->coalesce.size();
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
    if (impl->aggregateBodyBytes > impl->aggregateCapBytes ||
        len > impl->aggregateCapBytes - impl->aggregateBodyBytes)
    {
        impl->setStreamError(state, k413RequestEntityTooLarge);
        impl->respondError(state);
        return 0;
    }
    if (impl->effectiveRetainedBudget != 0 &&
        (impl->retainedBytes > impl->effectiveRetainedBudget ||
         len > impl->effectiveRetainedBudget - impl->retainedBytes))
    {
        ++impl->budgetExceeds;
        LOG_WARN << "HTTP/2 retained-bytes budget exceeded at DATA stream "
                 << streamId << " retained=" << impl->retainedBytes
                 << " budget=" << impl->effectiveRetainedBudget
                 << " count=" << impl->budgetExceeds;
        impl->setStreamError(state, k413RequestEntityTooLarge);
        impl->respondError(state);
        return 0;
    }
    impl->aggregateBodyBytes += len;
    state->bodyBytesStored += len;
    impl->retainedBytes += len;
    state->retainedBytes += len;
    if (len == 0)
    {
        return 0;
    }
    if (received >= impl->maxMemoryBodySizeCached)
    {
        state->coalesce.append(reinterpret_cast<const char *>(data), len);
        if (state->coalesce.size() >= Http2Session::Impl::kCoalesceBatchBytes)
        {
            if (!impl->flushCoalesce(state))
            {
                impl->respondError(state);
            }
        }
        return 0;
    }
    if (!req->appendToBody(reinterpret_cast<const char *>(data), len))
    {
        impl->setStreamError(state, k500InternalServerError);
        impl->respondError(state);
        return 0;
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
    if ((frame->hd.type == NGHTTP2_HEADERS ||
         frame->hd.type == NGHTTP2_DATA) &&
        frame->hd.stream_id > impl->lastStreamIdSeen)
    {
        impl->lastStreamIdSeen = frame->hd.stream_id;
    }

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
            if (*declared >
                HttpAppFrameworkImpl::instance().getClientMaxBodySize())
            {
                impl->setStreamError(state, k413RequestEntityTooLarge);
            }
            else if (!state->req->reserveBodySize(*declared))
            {
                impl->setStreamError(state, k500InternalServerError);
            }
        }
        if (state->hasError)
        {
            impl->respondError(state);
            return 0;
        }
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
            impl->finishStream(state);
        }
        return 0;
    }

    if (frame->hd.type == NGHTTP2_SETTINGS)
    {
        return 0;
    }

    if (frame->hd.type == NGHTTP2_GOAWAY)
    {
        impl->peerGoawayReceived = true;
        LOG_TRACE << "HTTP/2 peer GOAWAY last_stream_id="
                  << frame->goaway.last_stream_id
                  << " error_code=" << frame->goaway.error_code;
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
    if (auto state = impl->findStream(streamId))
    {
        impl->disarmStreamDeadline(state.get());
        if (impl->aggregateBodyBytes >= state->bodyBytesStored)
        {
            impl->aggregateBodyBytes -= state->bodyBytesStored;
        }
        else
        {
            impl->aggregateBodyBytes = 0;
        }
        if (impl->retainedBytes >= state->retainedBytes)
        {
            impl->retainedBytes -= state->retainedBytes;
        }
        else
        {
            impl->retainedBytes = 0;
        }
        state->streamClosed = true;
        if (state->dataHolder &&
            state->dataHolder->kind ==
                Http2ResponseHolder::Kind::kAsyncStream)
        {
            std::lock_guard<std::mutex> lock(state->dataHolder->asyncMutex);
            state->dataHolder->asyncClosed = true;
            state->dataHolder->asyncPending.clear();
            state->dataHolder->asyncOffset = 0;
        }
        impl->streams.erase(streamId);
    }
    return 0;
}

}

std::shared_ptr<drogon::Http2Session> drogon::Http2Session::create(
    const ultrantor::TcpConnectionPtr &conn)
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
    constexpr size_t kMaxStreamsCap =
        (std::numeric_limits<uint32_t>::max)();
    if (maxStreams > kMaxStreamsCap)
    {
        maxStreams = kMaxStreamsCap;
    }
    impl->maxConcurrentStreams = maxStreams;
    {
        const size_t maxBody =
            HttpAppFrameworkImpl::instance().getClientMaxBodySize();
        impl->aggregateCapBytes =
            (maxStreams > 0 &&
             maxBody > (std::numeric_limits<size_t>::max)() / maxStreams)
                ? (std::numeric_limits<size_t>::max)()
                : maxBody * maxStreams;
    }
    size_t maxHeaderList =
        HttpAppFrameworkImpl::instance().getClientMaxHeaderSectionSize();
    if (maxHeaderList == 0)
    {
        maxHeaderList = 64 * 1024;
    }
    if (maxHeaderList > kMaxStreamsCap)
    {
        maxHeaderList = kMaxStreamsCap;
    }
    impl->maxMemoryBodySizeCached =
        HttpAppFrameworkImpl::instance().getClientMaxMemoryBodySize();
    {
        const size_t explicitBudget =
            HttpAppFrameworkImpl::instance().getHttp2MaxRetainedBytes();
        if (explicitBudget > 0)
        {
            impl->effectiveRetainedBudget = explicitBudget;
        }
        else
        {
            impl->effectiveRetainedBudget =
                (maxStreams > 0 &&
                 maxHeaderList >
                     (std::numeric_limits<size_t>::max)() / maxStreams)
                    ? (std::numeric_limits<size_t>::max)()
                    : impl->aggregateCapBytes + maxStreams * maxHeaderList;
            if (impl->effectiveRetainedBudget < impl->aggregateCapBytes)
            {
                impl->effectiveRetainedBudget =
                    (std::numeric_limits<size_t>::max)();
            }
            // Default ceiling: the derived budget (aggregate + headers)
            // reaches ~106 MiB per connection at stock defaults, which
            // multiplies unboundedly with connection count. Cap the
            // derived value at 16 MiB unless explicitly configured.
            constexpr size_t kDefaultRetainedCeiling = 16 * 1024 * 1024;
            if (impl->effectiveRetainedBudget > kDefaultRetainedCeiling)
            {
                impl->effectiveRetainedBudget = kDefaultRetainedCeiling;
            }
        }
    }
    const nghttp2_settings_entry settings[] = {
        {NGHTTP2_SETTINGS_ENABLE_PUSH, 0},
        {NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS,
         static_cast<uint32_t>(maxStreams)},
        {NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE, kInitialWindowSize},
        {NGHTTP2_SETTINGS_MAX_HEADER_LIST_SIZE,
         static_cast<uint32_t>(maxHeaderList)},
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

drogon::Http2Session::~Http2Session() = default;

void drogon::Http2Session::onMessage(ultrantor::MsgBuffer *buf)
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
            const uint32_t goawayError =
                (consumed == NGHTTP2_ERR_BAD_CLIENT_MAGIC ||
                 consumed == NGHTTP2_ERR_PROTO ||
                 consumed == NGHTTP2_ERR_INVALID_FRAME ||
                 consumed == NGHTTP2_ERR_HTTP_MESSAGING ||
                 consumed == NGHTTP2_ERR_HEADER_COMP)
                    ? NGHTTP2_PROTOCOL_ERROR
                    : NGHTTP2_INTERNAL_ERROR;
            nghttp2_submit_goaway(impl->session,
                                  NGHTTP2_FLAG_NONE,
                                  impl->lastStreamIdSeen,
                                  goawayError,
                                  nullptr,
                                  0);
            impl->flushWrites(64 * 1024);
            impl->closed = true;
            impl->doTeardown();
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
        if (impl->writePending ||
            (impl->session && nghttp2_session_want_write(impl->session)))
        {
            impl->flushWrites();
        }
    }
    if (impl->teardownPending ||
        (!impl->closed && impl->session &&
         nghttp2_session_want_write(impl->session)))
    {
        impl->flushWrites();
    }
}

void drogon::Http2Session::onDisconnect()
{
    if (impl_)
    {
        impl_->beginTeardown();
    }
}

#else

namespace drogon
{
struct Http2Session::Impl
{
};
}

std::shared_ptr<drogon::Http2Session> drogon::Http2Session::create(
    const ultrantor::TcpConnectionPtr &conn)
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

void drogon::Http2Session::onMessage(ultrantor::MsgBuffer *buf)
{
    (void)buf;
}

void drogon::Http2Session::onDisconnect()
{
}

#endif
