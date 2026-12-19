#pragma once

#include <ultrantor/exports.h>
#include <ultrantor/utils/MsgBuffer.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace ultrantor
{
namespace http
{

enum class HttpMethod : std::uint8_t
{
    kGet = 0,
    kPost,
    kPut,
    kDelete,
    kHead,
    kOptions,
    kPatch,
    kConnect,
    kTrace,
    kUnknown
};

struct HttpHeaderView
{
    std::string_view name;
    std::string_view value;
};

struct HttpParserLimits
{
    std::size_t maxStartLineBytes{8192};
    std::size_t maxHeaderBytes{32768};
    std::size_t maxHeadersCount{128};
    std::size_t maxBodyBytes{16 * 1024 * 1024};
};

enum class ParseStatus : std::uint8_t
{
    kComplete = 0,
    kIncomplete,
    kError
};

namespace detail
{
struct ChunkedBodyDecodeState
{
    enum class Phase : std::uint8_t
    {
        kSizeLine = 0,
        kData,
        kDataCrlf,
        kTrailers
    };

    Phase phase{Phase::kSizeLine};
    std::size_t rawPos{0};
    std::size_t chunkRemaining{0};

    bool fresh() const noexcept
    {
        return phase == Phase::kSizeLine && rawPos == 0 && chunkRemaining == 0;
    }

    void reset() noexcept
    {
        phase = Phase::kSizeLine;
        rawPos = 0;
        chunkRemaining = 0;
    }
};

inline constexpr std::size_t kChunkRetainBytes = 8 * 1024;
}

struct ULTRANTOR_EXPORT HttpRequestView
{
    static constexpr std::size_t kInlineHeaders = 16;

    HttpMethod method{HttpMethod::kUnknown};
    std::string_view methodStr;
    std::string_view rawTarget;
    std::string_view path;
    std::string_view query;
    std::string_view version;
    std::array<HttpHeaderView, kInlineHeaders> inlineHeaders{};
    std::size_t inlineHeaderCount{0};
    std::vector<HttpHeaderView> extraHeaders;
    std::string_view body;
    std::size_t contentLength{0};
    bool hasContentLength{false};
    bool chunked{false};
    bool keepAlive{true};
    bool upgrade{false};

    void reset() noexcept
    {
        method = HttpMethod::kUnknown;
        methodStr = {};
        rawTarget = {};
        path = {};
        query = {};
        version = {};
        inlineHeaderCount = 0;
        extraHeaders.clear();
        body = {};
        contentLength = 0;
        hasContentLength = false;
        chunked = false;
        keepAlive = true;
        upgrade = false;
    }

    bool addHeader(std::string_view name,
                   std::string_view value,
                   std::size_t maxHeaders)
    {
        if (inlineHeaderCount + extraHeaders.size() >= maxHeaders)
        {
            return false;
        }
        if (inlineHeaderCount < kInlineHeaders)
        {
            inlineHeaders[inlineHeaderCount++] = HttpHeaderView{name, value};
        }
        else
        {
            extraHeaders.push_back(HttpHeaderView{name, value});
        }
        return true;
    }

    std::size_t headerCount() const noexcept
    {
        return inlineHeaderCount + extraHeaders.size();
    }

    std::string_view findHeader(std::string_view name) const noexcept;
};

struct ULTRANTOR_EXPORT HttpResponseView
{
    static constexpr std::size_t kInlineHeaders = 16;

    int statusCode{0};
    std::string_view version;
    std::string_view reason;
    std::array<HttpHeaderView, kInlineHeaders> inlineHeaders{};
    std::size_t inlineHeaderCount{0};
    std::vector<HttpHeaderView> extraHeaders;
    std::string_view body;
    std::size_t contentLength{0};
    bool hasContentLength{false};
    bool chunked{false};
    bool keepAlive{true};

    void reset() noexcept
    {
        statusCode = 0;
        version = {};
        reason = {};
        inlineHeaderCount = 0;
        extraHeaders.clear();
        body = {};
        contentLength = 0;
        hasContentLength = false;
        chunked = false;
        keepAlive = true;
    }

    bool addHeader(std::string_view name,
                   std::string_view value,
                   std::size_t maxHeaders)
    {
        if (inlineHeaderCount + extraHeaders.size() >= maxHeaders)
        {
            return false;
        }
        if (inlineHeaderCount < kInlineHeaders)
        {
            inlineHeaders[inlineHeaderCount++] = HttpHeaderView{name, value};
        }
        else
        {
            extraHeaders.push_back(HttpHeaderView{name, value});
        }
        return true;
    }

    std::string_view findHeader(std::string_view name) const noexcept;
};

class ULTRANTOR_EXPORT HttpRequestParser
{
  public:
    explicit HttpRequestParser(HttpParserLimits limits = {}) noexcept
        : limits_(limits)
    {
    }

    ParseStatus parse(const MsgBuffer &buf,
                      HttpRequestView &out,
                      std::size_t &consumedBytes);

    void reset() noexcept
    {
        chunkState_.reset();
        if (chunkDecoded_.capacity() > detail::kChunkRetainBytes)
            std::string().swap(chunkDecoded_);
        else
            chunkDecoded_.clear();
    }

  private:
    HttpParserLimits limits_;
    std::string chunkDecoded_;
    detail::ChunkedBodyDecodeState chunkState_;
};

class ULTRANTOR_EXPORT HttpResponseParser
{
  public:
    explicit HttpResponseParser(HttpParserLimits limits = {}) noexcept
        : limits_(limits)
    {
    }

    ParseStatus parse(const MsgBuffer &buf,
                      HttpResponseView &out,
                      std::size_t &consumedBytes,
                      bool headRequest = false);

    void reset() noexcept
    {
        chunkState_.reset();
        if (chunkDecoded_.capacity() > detail::kChunkRetainBytes)
            std::string().swap(chunkDecoded_);
        else
            chunkDecoded_.clear();
    }

  private:
    HttpParserLimits limits_;
    std::string chunkDecoded_;
    detail::ChunkedBodyDecodeState chunkState_;
};

ULTRANTOR_EXPORT bool iequalsAscii(std::string_view a,
                                 std::string_view b) noexcept;

}
}
