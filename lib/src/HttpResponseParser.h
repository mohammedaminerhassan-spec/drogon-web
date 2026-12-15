#pragma once

#include "impl_forwards.h"
#include <ultrantor/utils/NonCopyable.h>
#include <ultrantor/net/TcpConnection.h>
#include <ultrantor/utils/MsgBuffer.h>
#include <list>
#include <mutex>

namespace drogon
{
class HttpResponseParser : public ultrantor::NonCopyable
{
  public:
    enum class HttpResponseParseStatus
    {
        kExpectResponseLine,
        kExpectHeaders,
        kExpectBody,
        kExpectChunkLen,
        kExpectChunkBody,
        kExpectChunkBodyCrlf,
        kExpectLastEmptyChunk,
        kExpectClose,
        kGotAll,
    };

    explicit HttpResponseParser(const ultrantor::TcpConnectionPtr &connPtr);
    bool parseResponse(ultrantor::MsgBuffer *buf, bool forConnect = false);
    bool parseResponseOnClose();
    bool shouldCloseConnection() const;

    bool gotAll() const
    {
        return status_ == HttpResponseParseStatus::kGotAll;
    }

    void setForHeadMethod()
    {
        parseResponseForHeadMethod_ = true;
    }
    void setMaxHeaderSize(size_t maxSize)
    {
        maxHeaderSize_ = maxSize ? maxSize : kDefaultMaxHeaderSize;
    }
    void setMaxBodySize(size_t maxSize)
    {
        maxBodySize_ = maxSize;
    }

    void reset();

    const HttpResponseImplPtr &responseImpl() const
    {
        return responsePtr_;
    }
    size_t bufferedBodyBytes() const;
    size_t bufferedHeaderCount() const;
    size_t retainedBytesEstimate() const;

  private:
    static constexpr size_t kDefaultMaxHeaderSize = 64 * 1024;
    static constexpr size_t kMaxHeaderCount = 100;
    static constexpr size_t kMaxTrailerCount = 100;
    static constexpr size_t kMaxTrailerSize = 64 * 1024;
    static constexpr size_t kMaxChunkLenLineSize = 8 * 1024;

    bool processResponseLine(const char *begin, const char *end);
    bool appendBody(const char *data, size_t len);

    HttpResponseParseStatus status_;
    HttpResponseImplPtr responsePtr_;
    bool parseResponseForHeadMethod_{false};
    size_t leftBodyLength_{0};
    size_t currentChunkLength_{0};
    size_t maxHeaderSize_{kDefaultMaxHeaderSize};
    size_t headerSize_{0};
    size_t headerCount_{0};
    size_t maxBodySize_{0};
    size_t bodySize_{0};
    size_t trailerCount_{0};
    size_t trailerSize_{0};
    std::weak_ptr<ultrantor::TcpConnection> conn_;
};

}
