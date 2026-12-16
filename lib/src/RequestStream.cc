#include "MultipartStreamParser.h"
#include "HttpRequestImpl.h"

#include <drogon/RequestStream.h>
#include <variant>

namespace drogon
{
class RequestStreamImpl : public RequestStream
{
  public:
    RequestStreamImpl(const HttpRequestImplPtr &req) : weakReq_(req)
    {
    }

    ~RequestStreamImpl() override
    {
        if (isSet_.exchange(true))
        {
            return;
        }
        if (auto req = weakReq_.lock())
        {
            setHandlerInLoop(req, RequestStreamReader::newNullReader());
        }
    }

    void setStreamReader(RequestStreamReaderPtr reader) override
    {
        if (isSet_.exchange(true))
        {
            return;
        }

        if (auto req = weakReq_.lock())
        {
            setHandlerInLoop(req, std::move(reader));
        }
    }

    void setHandlerInLoop(const HttpRequestImplPtr &req,
                          RequestStreamReaderPtr reader)
    {
        if (!req->isStreamMode())
        {
            return;
        }
        auto loop = req->getLoop();
        if (loop->isInLoopThread())
        {
            req->setStreamReader(std::move(reader));
        }
        else
        {
            loop->queueInLoop([req, reader = std::move(reader)]() mutable {
                req->setStreamReader(std::move(reader));
            });
        }
    }

  private:
    std::weak_ptr<HttpRequestImpl> weakReq_;
    std::atomic_bool isSet_{false};
};

namespace internal
{
RequestStreamPtr createRequestStream(const HttpRequestPtr &req)
{
    auto reqImpl = std::static_pointer_cast<HttpRequestImpl>(req);
    if (!reqImpl->isStreamMode())
    {
        return nullptr;
    }
    return std::make_shared<RequestStreamImpl>(
        std::static_pointer_cast<HttpRequestImpl>(req));
}
}
class DefaultStreamReader : public RequestStreamReader
{
  public:
    DefaultStreamReader(StreamDataCallback dataCb,
                        StreamFinishCallback finishCb)
        : dataCb_(std::move(dataCb)), finishCb_(std::move(finishCb))
    {
    }

    void onStreamData(const char *data, size_t length) override
    {
        if (dataCb_)
        {
            dataCb_(data, length);
        }
    }

    void onStreamFinish(std::exception_ptr ex) override
    {
        if (finishCb_)
        {
            finishCb_(std::move(ex));
        }
    }

  private:
    StreamDataCallback dataCb_;
    StreamFinishCallback finishCb_;
};
class NullStreamReader : public RequestStreamReader
{
  public:
    void onStreamData(const char *, size_t /*length*/) override
    {
    }

    void onStreamFinish(std::exception_ptr) override
    {
    }
};
class MultipartStreamReader : public RequestStreamReader
{
  public:
    MultipartStreamReader(const std::string &contentType,
                          MultipartHeaderCallback headerCb,
                          StreamDataCallback dataCb,
                          StreamFinishCallback finishCb)
        : parser_(contentType),
          headerCb_(std::move(headerCb)),
          dataCb_(std::move(dataCb)),
          finishCb_(std::move(finishCb))
    {
    }

    void setMultipartLimits(size_t maxParts,
                            size_t maxHeaderLines,
                            size_t maxTotalHeaderSize) override
    {
        parser_.setMaxParts(maxParts);
        parser_.setMaxHeaderLines(maxHeaderLines);
        parser_.setMaxTotalHeaderSize(maxTotalHeaderSize);
    }

    void onStreamData(const char *data, size_t length) override
    {
        if (!parser_.isValid() || parser_.isFinished())
        {
            return;
        }
        parser_.parse(data, length, headerCb_, dataCb_);
        if (!finishCb_)
        {
            return;
        }
        if (!parser_.isValid())
        {
            finishCb_(std::make_exception_ptr(
                std::runtime_error("invalid multipart data")));
        }
        else if (parser_.isFinished())
        {
            finishCb_({});
        }
    }

    void onStreamFinish(std::exception_ptr ex) override
    {
        if (!finishCb_ || !parser_.isValid() || parser_.isFinished())
        {
            return;
        }

        if (!ex)
        {
            finishCb_(std::make_exception_ptr(
                std::runtime_error("incomplete multipart data")));
        }
        else
        {
            finishCb_(std::move(ex));
        }
    }

  private:
    MultipartStreamParser parser_;
    MultipartHeaderCallback headerCb_;
    StreamDataCallback dataCb_;
    StreamFinishCallback finishCb_;
};

RequestStreamReaderPtr RequestStreamReader::newReader(
    StreamDataCallback dataCb,
    StreamFinishCallback finishCb)
{
    return std::make_shared<DefaultStreamReader>(std::move(dataCb),
                                                 std::move(finishCb));
}

RequestStreamReaderPtr RequestStreamReader::newNullReader()
{
    return std::make_shared<NullStreamReader>();
}

RequestStreamReaderPtr RequestStreamReader::newMultipartReader(
    const HttpRequestPtr &req,
    MultipartHeaderCallback headerCb,
    StreamDataCallback dataCb,
    StreamFinishCallback finishCb)
{
    return std::make_shared<MultipartStreamReader>(req->getHeader(
                                                       "content-type"),
                                                   std::move(headerCb),
                                                   std::move(dataCb),
                                                   std::move(finishCb));
}

}
