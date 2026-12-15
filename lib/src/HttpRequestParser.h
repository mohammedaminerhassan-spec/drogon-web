#pragma once

#include <drogon/HttpTypes.h>
#include <ultrantor/net/TcpConnection.h>
#include <ultrantor/utils/MsgBuffer.h>
#include <ultrantor/utils/NonCopyable.h>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include "impl_forwards.h"

namespace drogon
{
class PendingHttpRequest;

class HttpRequestParser : public ultrantor::NonCopyable,
                          public std::enable_shared_from_this<HttpRequestParser>
{
  public:
    enum class HttpRequestParseStatus
    {
        kExpectMethod,
        kExpectRequestLine,
        kExpectHeaders,
        kExpectBody,
        kExpectChunkLen,
        kExpectChunkBody,
        kExpectTrailers,
        kGotAll,
    };

    explicit HttpRequestParser(const ultrantor::TcpConnectionPtr &connPtr);

    int parseRequest(ultrantor::MsgBuffer *buf);

    bool gotAll() const
    {
        return status_ == HttpRequestParseStatus::kGotAll;
    }

    void reset();

    const HttpRequestImplPtr &requestImpl() const
    {
        return request_;
    }

    void setPendingStream(std::shared_ptr<PendingHttpRequest> pending)
    {
        pendingStream_ = std::move(pending);
    }

    const WebSocketConnectionImplPtr &webSocketConn() const
    {
        return websockConnPtr_;
    }

    void setWebsockConnection(const WebSocketConnectionImplPtr &conn)
    {
        websockConnPtr_ = conn;
    }
    // Returns a stable sequence number for the new slot; completion
    // via pushResponseToPipeliningAt(seq, ...) is O(1) (indices into
    // the deque shift as fronts pop, sequences do not).
    uint64_t pushRequestToPipelining(const HttpRequestPtr &, bool isHeadMethod);
    bool pushResponseToPipelining(const HttpRequestPtr &, HttpResponsePtr);
    bool pushResponseToPipeliningAt(uint64_t seq,
                                    const HttpRequestPtr &,
                                    HttpResponsePtr);
    void popReadyResponses(std::vector<std::pair<HttpResponsePtr, bool>> &);

    size_t numberOfRequestsInPipelining() const
    {
        return requestPipelining_.size();
    }

    bool emptyPipelining()
    {
        return requestPipelining_.empty();
    }

    bool isStop() const
    {
        return stopWorking_;
    }

    void stop()
    {
        stopWorking_ = true;
    }

    size_t numberOfRequestsParsed() const
    {
        return requestsCounter_;
    }

    ultrantor::MsgBuffer &getBuffer()
    {
        return sendBuffer_;
    }

    std::vector<std::pair<HttpResponsePtr, bool>> &getResponseBuffer()
    {
        assert(loop_->isInLoopThread());
        if (!responseBuffer_)
        {
            responseBuffer_ =
                std::unique_ptr<std::vector<std::pair<HttpResponsePtr, bool>>>(
                    new std::vector<std::pair<HttpResponsePtr, bool>>);
        }
        return *responseBuffer_;
    }

    std::vector<HttpRequestImplPtr> &getRequestBuffer()
    {
        assert(loop_->isInLoopThread());
        if (!requestBuffer_)
        {
            requestBuffer_ = std::unique_ptr<std::vector<HttpRequestImplPtr>>(
                new std::vector<HttpRequestImplPtr>);
        }
        return *requestBuffer_;
    }

  private:
    static constexpr size_t kMaxPooledRequests = 64;
    HttpRequestImplPtr makeRequestForPool(HttpRequestImpl *p);
    void recyclePooledRequest(HttpRequestImpl *p);
    bool processRequestLine(const char *begin, const char *end);
    int parseRequestInternal(ultrantor::MsgBuffer *buf);
    void armRequestDeadline();
    HttpRequestParseStatus status_;
    ultrantor::EventLoop *loop_;
    HttpRequestImplPtr request_;
    std::shared_ptr<PendingHttpRequest> pendingStream_;
    WebSocketConnectionImplPtr websockConnPtr_;
    std::deque<std::pair<HttpRequestPtr, std::pair<HttpResponsePtr, bool>>>
        requestPipelining_;
    // Sequence of requestPipelining_.front(); incremented on every
    // pop so slot sequences stay valid across deque size changes.
    uint64_t pipeliningBase_{0};
    size_t requestsCounter_{0};
    std::weak_ptr<ultrantor::TcpConnection> conn_;
    bool stopWorking_{false};
    ultrantor::MsgBuffer sendBuffer_;
    std::unique_ptr<std::vector<std::pair<HttpResponsePtr, bool>>>
        responseBuffer_;
    std::unique_ptr<std::vector<HttpRequestImplPtr>> requestBuffer_;
    std::vector<HttpRequestImplPtr> requestsPool_;
    size_t currentChunkLength_{0};
    size_t remainContentLength_{0};
    size_t headerSectionSize_{0};
    size_t headerCount_{0};
    // Offset (from the current line start) up to which the fused
    // CRLF/bare-LF scan has already progressed. Lines that arrive in
    // fragments resume here instead of rescanning from the line
    // start on every segment (which was quadratic in fragment
    // count). Reset to 0 whenever a line is consumed.
    size_t scanResume_{0};
    uint64_t requestGeneration_{0};
    bool requestDeadlineArmed_{false};
    ultrantor::TimerId requestDeadlineTimer_{0};
};

}
