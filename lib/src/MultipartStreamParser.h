#pragma once
#include <drogon/exports.h>
#include <drogon/RequestStream.h>
#include <string>

namespace drogon
{
class DROGON_EXPORT MultipartStreamParser
{
  public:
    MultipartStreamParser(const std::string &contentType);

    void parse(const char *data,
               size_t length,
               const RequestStreamReader::MultipartHeaderCallback &headerCb,
               const RequestStreamReader::StreamDataCallback &dataCb);

    bool isFinished() const
    {
        return isFinished_;
    }

    bool isValid() const
    {
        return isValid_;
    }
    static constexpr size_t kDefaultMaxParts = 1000;
    static constexpr size_t kDefaultMaxHeaderLines = 100;
    static constexpr size_t kDefaultMaxTotalHeaderSize = 64 * 1024;

    void setMaxParts(size_t maxParts)
    {
        maxParts_ = maxParts ? maxParts : kDefaultMaxParts;
    }
    size_t getMaxParts() const
    {
        return maxParts_;
    }
    void setMaxHeaderLines(size_t maxLines)
    {
        maxHeaderLines_ = maxLines ? maxLines : kDefaultMaxHeaderLines;
    }
    size_t getMaxHeaderLines() const
    {
        return maxHeaderLines_;
    }
    void setMaxTotalHeaderSize(size_t maxSize)
    {
        maxTotalHeaderSize_ =
            maxSize ? maxSize : kDefaultMaxTotalHeaderSize;
    }
    size_t getMaxTotalHeaderSize() const
    {
        return maxTotalHeaderSize_;
    }

  private:
    const std::string dash_ = "--";
    const std::string crlf_ = "\r\n";
    std::string boundary_;
    std::string dashBoundaryCrlf_;
    std::string crlfDashBoundary_;

    struct Buffer
    {
      public:
        std::string_view view() const;
        void append(const char *data, size_t length);
        size_t size() const;
        void eraseFront(size_t length);
        void clear();

      private:
        std::string buffer_;
        size_t bufHead_{0};
        size_t bufTail_{0};
    } buffer_;

    enum class Status
    {
        kExpectFirstBoundary = 0,
        kExpectNewEntry = 1,
        kExpectHeader = 2,
        kExpectBody = 3,
        kExpectEndOrNewEntry = 4,
    } status_{Status::kExpectFirstBoundary};

    MultipartHeader currentHeader_;
    bool isValid_{true};
    bool isFinished_{false};
    size_t maxParts_{kDefaultMaxParts};
    size_t maxHeaderLines_{kDefaultMaxHeaderLines};
    size_t maxTotalHeaderSize_{kDefaultMaxTotalHeaderSize};
    size_t partCount_{0};
    size_t headerLines_{0};
    size_t headerBytes_{0};
};
}
