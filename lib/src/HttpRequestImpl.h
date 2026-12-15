#pragma once

#include "HttpUtils.h"
#include "CacheFile.h"
#include "impl_forwards.h"
#include <drogon/utils/Arena.h>
#include <drogon/utils/Utilities.h>
#include <drogon/HttpRequest.h>
#include <drogon/RequestStream.h>
#include <drogon/utils/Utilities.h>
#include <ultrantor/net/EventLoop.h>
#include <ultrantor/net/InetAddress.h>
#include <ultrantor/net/Certificate.h>
#include <ultrantor/utils/Logger.h>
#include <ultrantor/utils/MsgBuffer.h>
#include <ultrantor/utils/NonCopyable.h>
#include <ultrantor/net/TcpConnection.h>
#include <algorithm>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include <string_view>
#include <future>
#include <unordered_map>
#include <assert.h>
#include <stdio.h>
class HttpRequestImplCacheFileTestAccess;

namespace ultrantor
{
struct IoSlice;
}

namespace drogon
{
enum class StreamDecompressStatus
{
    TooLarge,
    DecompressError,
    NotSupported,
    Ok
};

enum class ReqStreamStatus
{
    None = 0,
    Open = 1,
    Finish = 2,
    Error = 3
};

class HttpRequestImpl : public HttpRequest
{
  public:
    friend class HttpRequestParser;
    friend class ::HttpRequestImplCacheFileTestAccess;

    explicit HttpRequestImpl(ultrantor::EventLoop *loop)
        : creationDate_(ultrantor::Date::now()), loop_(loop)
    {
    }

    void reset()
    {
        method_ = Invalid;
        previousMethod_ = Invalid;
        version_ = Version::kUnknown;
        flagForParsingJson_ = false;
        headers_.clear();
        headerViews_.clear();
        headersMaterialized_ = false;
        cookies_.clear();
        cookiesMaterialized_ = false;
        cookieViewPending_ = false;
        cookieHeaderView_ = {};
        contentLengthHeaderValue_.reset();
        realContentLength_ = 0;
        flagForParsingParameters_ = false;
        path_.clear();
        if (path_.capacity() > 65536)
            std::string().swap(path_);
        originalPath_.clear();
        if (originalPath_.capacity() > 65536)
            std::string().swap(originalPath_);
        pathEncode_ = true;
        matchedPathPattern_ = "";
        query_.clear();
        if (query_.capacity() > 65536)
            std::string().swap(query_);
        parameters_.clear();
        arena_.reset();
        jsonPtr_.reset();
        sessionPtr_.reset();
        attributesPtr_.reset();
        cacheFilePtr_.reset();
        expectPtr_.reset();
        content_.clear();
        if (content_.capacity() > 65536)
            std::string().swap(content_);
        contentType_ = CT_TEXT_PLAIN;
        flagForParsingContentType_ = false;
        contentTypeString_.clear();
        keepAlive_ = true;
        passThrough_ = false;
        isOnSecureConnection_ = false;
        jsonParsingErrorPtr_.reset();
        peerCertificate_.reset();
        routingParams_.clear();
        routingParamViews_.clear();
        routingViewsPending_ = false;
        iovHeaderBuffer_.clear();
        if (iovHeaderBuffer_.capacity() > 4096)
            std::string().swap(iovHeaderBuffer_);
        iovRenderBuffer_.retrieveAll();
        streamStatus_ = ReqStreamStatus::None;
        streamReaderPtr_.reset();
        streamFinishCb_ = nullptr;
        streamExceptionPtr_ = nullptr;
        startProcessing_ = false;
        connPtr_.reset();
    }

    ultrantor::EventLoop *getLoop()
    {
        return loop_;
    }

    void setVersion(Version v)
    {
        version_ = v;
        if (version_ == Version::kHttp10)
        {
            keepAlive_ = false;
        }
    }

    Version version() const override
    {
        return version_;
    }

    const char *versionString() const override;

    bool setMethod(const char *start, const char *end);

    void setSecure(bool secure)
    {
        isOnSecureConnection_ = secure;
    }

    void setMethod(const HttpMethod method) override
    {
        previousMethod_ = method_;
        method_ = method;
        return;
    }

    HttpMethod method() const override
    {
        return method_;
    }

    bool isHead() const override
    {
        return (method_ == HttpMethod::Head) ||
               ((method_ == HttpMethod::Get) &&
                (previousMethod_ == HttpMethod::Head));
    }

    const char *methodString() const override;

    void setPath(const char *start, const char *end)
    {
        if (std::find(start, end, '%') != end)
        {
            originalPath_.append(start, end);
            path_ = utils::urlDecodePath(start, end);
        }
        else
        {
            path_.append(start, end);
        }
    }

    const std::vector<std::string> &getRoutingParameters() const override
    {
        // Lazily materialize the owning storage from the view-based
        // captures on first public-API access; the binder hot path
        // consumes routingParameterViews() directly and never pays
        // for these copies.
        if (routingViewsPending_)
        {
            routingParams_.clear();
            routingParams_.reserve(routingParamViews_.size());
            for (const auto &view : routingParamViews_)
                routingParams_.emplace_back(view.data(), view.size());
            routingViewsPending_ = false;
        }
        return routingParams_;
    }

    void setRoutingParameters(std::vector<std::string> &&params) override
    {
        routingParams_ = std::move(params);
        routingParamViews_.clear();
        routingViewsPending_ = false;
    }

    // Internal view-based capture storage used by the router/binder
    // hot path. Views reference path_/query values owned by this
    // request and stay valid until reset()/swap().
    void setRoutingParameterViews(std::vector<std::string_view> &&views)
    {
        routingParamViews_ = std::move(views);
        routingViewsPending_ = true;
        routingParams_.clear();
    }

    const std::vector<std::string_view> &routingParameterViews() const
    {
        return routingParamViews_;
    }

    void setPath(const std::string &path) override
    {
        path_ = path;
    }

    void setPath(std::string &&path) override
    {
        path_ = std::move(path);
    }

    void setPathEncode(bool pathEncode) override
    {
        pathEncode_ = pathEncode;
    }

    const SafeStringMap<std::string> &parameters() const override
    {
        parseParametersOnce();
        return parameters_;
    }

    const std::string &getParameter(const std::string &key) const override
    {
        static const std::string defaultVal;
        parseParametersOnce();
        auto iter = parameters_.find(key);
        if (iter != parameters_.end())
            return iter->second;
        return defaultVal;
    }

    const std::string &path() const override
    {
        return path_;
    }

    const std::string &getOriginalPath() const override
    {
        return originalPath_.empty() ? path_ : originalPath_;
    }

    void setQuery(const char *start, const char *end)
    {
        query_.assign(start, end);
    }

    void setQuery(const std::string &query)
    {
        query_ = query;
    }

    std::string_view bodyView() const
    {
        if (isStreamMode())
        {
            return emptySv_;
        }
        if (cacheFilePtr_)
        {
            return cacheFilePtr_->getStringView();
        }
        return content_;
    }

    const char *bodyData() const override
    {
        if (isStreamMode())
        {
            return emptySv_.data();
        }
        if (cacheFilePtr_)
        {
            return cacheFilePtr_->getStringView().data();
        }
        return content_.data();
    }

    size_t bodyLength() const override
    {
        if (isStreamMode())
        {
            return emptySv_.length();
        }
        if (cacheFilePtr_)
        {
            return cacheFilePtr_->getStringView().length();
        }
        return content_.length();
    }

    bool appendToBody(const char *data, size_t length);

    bool reserveBodySize(size_t length);

    std::string_view queryView() const
    {
        return query_;
    }

    std::string_view contentView() const
    {
        if (isStreamMode())
        {
            return emptySv_;
        }
        if (cacheFilePtr_)
            return cacheFilePtr_->getStringView();
        return content_;
    }

    const std::string &query() const override
    {
        return query_;
    }

    const ultrantor::InetAddress &peerAddr() const override
    {
        return peer_;
    }

    const ultrantor::InetAddress &localAddr() const override
    {
        return local_;
    }

    const ultrantor::Date &creationDate() const override
    {
        return creationDate_;
    }

    const ultrantor::CertificatePtr &peerCertificate() const override
    {
        return peerCertificate_;
    }

    void setCreationDate(const ultrantor::Date &date)
    {
        creationDate_ = date;
    }

    void setPeerAddr(const ultrantor::InetAddress &peer)
    {
        peer_ = peer;
    }

    void setLocalAddr(const ultrantor::InetAddress &local)
    {
        local_ = local;
    }

    void setPeerCertificate(const ultrantor::CertificatePtr &cert)
    {
        peerCertificate_ = cert;
    }

    void setConnectionPtr(const std::shared_ptr<ultrantor::TcpConnection> &ptr)
    {
        connPtr_ = ptr;
    }

    bool addHeader(std::string_view line);

    // View-based counterpart of addHeader(field, value) for
    // protocol-ingestion paths (HTTP/2, HTTP/3 pseudo-headers):
    // stores arena copies and keeps the request on the unmaterialized
    // view path. Duplicate fields replace the existing value, exactly
    // like the public addHeader overloads.
    void addHeaderView(std::string_view field, std::string_view value);

    // Parser-internal view mutation for the chunked-transfer finish
    // path: updates the arena views (or the materialized map when it
    // is already authoritative) without forcing materialization.
    void setContentLengthHeaderView(size_t length);
    void removeHeaderView(std::string_view lowerField);

    void removeHeader(std::string key) override
    {
        internal::lowercaseAsciiInPlace(key);
        removeHeaderBy(key);
    }

    void removeHeaderBy(const std::string &lowerKey)
    {
        materializeHeaders();
        headers_.erase(lowerKey);
    }

    void clearHeaders() override
    {
        headers_.clear();
        headerViews_.clear();
        headersMaterialized_ = true;
    }

    const std::string &getHeader(std::string field) const override
    {
        internal::lowercaseAsciiInPlace(field);
        return getHeaderBy(field);
    }

    const std::string &getHeaderBy(const std::string &lowerField) const
    {
        materializeHeaders();
        static const std::string defaultVal;
        auto it = headers_.find(lowerField);
        if (it != headers_.end())
        {
            return it->second;
        }
        return defaultVal;
    }

    // Zero-copy header lookup for framework hot paths: searches the
    // arena-backed views (or the materialized map) without building
    // the map. Key matching is case-insensitive. Returns an empty
    // view when the header is absent or present with an empty value,
    // mirroring getHeaderBy.
    std::string_view findHeaderView(std::string_view lowerField) const;

    const std::string &getCookie(const std::string &field) const override
    {
        materializeCookies();
        static const std::string defaultVal;
        auto it = cookies_.find(field);
        if (it != cookies_.end())
        {
            return it->second;
        }
        return defaultVal;
    }

    const SafeStringMap<std::string> &headers() const override
    {
        materializeHeaders();
        return headers_;
    }

    const SafeStringMap<std::string> &cookies() const override
    {
        materializeCookies();
        return cookies_;
    }

    std::optional<size_t> getContentLengthHeaderValue() const
    {
        return contentLengthHeaderValue_;
    }

    size_t realContentLength() const override
    {
        return realContentLength_;
    }

    void setParameter(const std::string &key, const std::string &value) override
    {
        flagForParsingParameters_ = true;
        parameters_[key] = value;
    }

    void setQueryParameter(const std::string &key,
                           const std::string &value) override
    {
        if (!query_.empty())
        {
            query_.append("&");
        }
        query_.append(utils::urlEncodeComponent(key));
        query_.append("=");
        query_.append(utils::urlEncodeComponent(value));
    }

    void setBodyParameter(const std::string &key,
                          const std::string &value) override
    {
        assert(contentType_ == CT_MULTIPART_FORM_DATA ||
               contentType_ == CT_APPLICATION_X_FORM);
        flagForParsingParameters_ = true;
        parameters_[key] = value;
    }

    const std::string &getContent() const
    {
        return content_;
    }

    void swap(HttpRequestImpl &that) noexcept;

    void setContent(const std::string &content)
    {
        content_ = content;
    }

    void setBody(const std::string &body) override
    {
        content_ = body;
    }

    void setBody(std::string &&body) override
    {
        content_ = std::move(body);
    }

    void addHeader(std::string field, const std::string &value) override
    {
        if (!isValidHeader(field, value))
            return;
        materializeHeaders();
        internal::lowercaseAsciiInPlace(field);
        headers_[std::move(field)] = value;
    }

    void addHeader(std::string field, std::string &&value) override
    {
        if (!isValidHeader(field, value))
            return;
        materializeHeaders();
        internal::lowercaseAsciiInPlace(field);
        headers_[std::move(field)] = std::move(value);
    }

    void addCookie(std::string key, std::string value) override
    {
        if (!isValidCookie(key, value))
            return;
        materializeCookies();
        cookies_[std::move(key)] = std::move(value);
    }

    void setPassThrough(bool flag) override
    {
        passThrough_ = flag;
    }

    bool passThrough() const
    {
        return passThrough_;
    }

    void appendToBuffer(ultrantor::MsgBuffer *output,
                        std::string_view proxyTargetAuthority = {},
                        bool tunneled = false,
                        const std::string *proxyAuthorization = nullptr) const;
    void appendToIovecs(std::vector<ultrantor::IoSlice> &out) const;

    const SessionPtr &session() const override
    {
        return sessionPtr_;
    }

    void setSession(const SessionPtr &session)
    {
        sessionPtr_ = session;
    }

    const AttributesPtr &attributes() const override
    {
        if (!attributesPtr_)
        {
            attributesPtr_ = std::make_shared<Attributes>();
        }
        return attributesPtr_;
    }

    const std::shared_ptr<JsonValue> &jsonObject() const override
    {
        if (!flagForParsingJson_)
        {
            flagForParsingJson_ = true;
            parseJson();
        }
        return jsonPtr_;
    }

    void setCustomContentTypeString(const std::string &type) override
    {
        bool haveHeader = type.find("content-type: ") == 0;
        bool haveCRLF = type.rfind("\r\n") == type.size() - 2;

        size_t endOffset = 0;
        if (haveHeader)
            endOffset += 14;
        if (haveCRLF)
            endOffset += 2;
        std::string contentTypeString{type.begin() + (haveHeader ? 14 : 0),
                                      type.end() - endOffset};
        if (!isValidHeader("content-type", contentTypeString))
        {
            LOG_ERROR << "Invalid characters in content-type, ignored";
            return;
        }
        contentType_ = CT_NONE;
        flagForParsingContentType_ = true;
        contentTypeString_ = std::move(contentTypeString);
    }

    void setContentTypeCode(const ContentType type) override
    {
        contentType_ = type;
        flagForParsingContentType_ = true;
        auto &typeStr = contentTypeToMime(type);
        setContentType(std::string(typeStr.data(), typeStr.length()));
    }

    void setContentTypeString(const char *typeString,
                              size_t typeStringLength) override;
    ContentType contentType() const override
    {
        parseContentTypeAndString();
        return contentType_;
    }

    const char *matchedPathPatternData() const override
    {
        return matchedPathPattern_.data();
    }

    size_t matchedPathPatternLength() const override
    {
        return matchedPathPattern_.length();
    }

    void setMatchedPathPattern(const std::string &pathPattern)
    {
        matchedPathPattern_ = pathPattern;
    }

    const std::string &expect() const
    {
        static const std::string none{""};
        if (expectPtr_)
            return *expectPtr_;
        return none;
    }

    bool keepAlive() const
    {
        return keepAlive_;
    }

    bool connected() const noexcept override
    {
        if (auto conn = connPtr_.lock())
        {
            return conn->connected();
        }
        return false;
    }

    const std::weak_ptr<ultrantor::TcpConnection> &getConnectionPtr()
        const noexcept override
    {
        return connPtr_;
    }

    bool isOnSecureConnection() const noexcept override
    {
        return isOnSecureConnection_;
    }

    const std::string &getJsonError() const override
    {
        static const std::string none{""};
        if (jsonParsingErrorPtr_)
            return *jsonParsingErrorPtr_;
        return none;
    }

    StreamDecompressStatus decompressBody();
    ReqStreamStatus streamStatus() const
    {
        return streamStatus_;
    }

    bool isStreamMode() const
    {
        return streamStatus_ > ReqStreamStatus::None;
    }

    void streamStart();
    void streamFinish();
    void streamError(std::exception_ptr ex);

    void setStreamReader(RequestStreamReaderPtr reader);
    void waitForStreamFinish(std::function<void()> &&cb);
    void quitStreamMode();

    void startProcessing()
    {
        startProcessing_ = true;
    }

    bool isProcessingStarted() const
    {
        return startProcessing_;
    }

    ~HttpRequestImpl() override;

  protected:
    friend class HttpRequest;

    void setContentType(const std::string &contentType)
    {
        if (!isValidHeader("content-type", contentType))
            return;
        contentTypeString_ = contentType;
    }

    void setContentType(std::string &&contentType)
    {
        if (!isValidHeader("content-type", contentType))
            return;
        contentTypeString_ = std::move(contentType);
    }

    void parseContentTypeAndString() const
    {
        if (!flagForParsingContentType_)
        {
            flagForParsingContentType_ = true;
            auto contentTypeString = findHeaderView("content-type");
            if (contentTypeString.empty())
            {
                contentType_ = CT_NONE;
            }
            else
            {
                contentType_ = parseContentType(
                    internal::headerValueBeforeParameters(contentTypeString));

                if (contentType_ == CT_NONE)
                    contentType_ = CT_CUSTOM;
                contentTypeString_ = std::string(contentTypeString);
            }
        }
    }

  private:
    void materializeHeaders() const;
    void storeHeaderView(std::string_view fieldView,
                         std::string_view valueView);
    bool addHeaderViewLine(std::string_view line);
    void parseCookieHeader(std::string_view value) const;
    void materializeCookies() const;
    void storeCookieHeader(std::string_view value) const;
    void parseParameters() const;

    void parseParametersOnce() const
    {
        if (!flagForParsingParameters_)
        {
            flagForParsingParameters_ = true;
            parseParameters();
        }
    }

    void createTmpFile();
    void parseJson() const;
#ifdef USE_BROTLI
    StreamDecompressStatus decompressBodyBrotli() noexcept;
#endif
#ifdef USE_ZSTD
    StreamDecompressStatus decompressBodyZstd() noexcept;
#endif
    StreamDecompressStatus decompressBodyGzip() noexcept;

    static constexpr const std::string_view emptySv_{""};

    mutable bool flagForParsingParameters_{false};
    mutable bool flagForParsingJson_{false};
    HttpMethod method_{Invalid};
    HttpMethod previousMethod_{Invalid};
    Version version_{Version::kUnknown};
    std::string path_;
    std::string originalPath_;
    bool pathEncode_{true};
    std::string_view matchedPathPattern_{""};
    std::string query_;
    struct HeaderView
    {
        std::string_view name;
        std::string_view value;
        uint32_t hash{0};
    };
    // Parsed headers live in arena-backed views (name lowercased at
    // parse time) until materializeHeaders() builds headers_ from
    // them. headersMaterialized_ is true once headers_ is authoritative.
    mutable SafeStringMap<std::string> headers_;
    mutable std::vector<HeaderView> headerViews_;
    mutable bool headersMaterialized_{false};
    // Cookies are parsed lazily from the arena-copied Cookie header
    // view, mirroring the header-view design: requests that never
    // read cookies (the common case) pay no map insertions.
    mutable SafeStringMap<std::string> cookies_;
    mutable std::string_view cookieHeaderView_{};
    mutable bool cookieViewPending_{false};
    mutable bool cookiesMaterialized_{false};
    std::optional<size_t> contentLengthHeaderValue_;
    size_t realContentLength_{0};
    mutable SafeStringMap<std::string> parameters_;
    mutable utils::Arena arena_;
    mutable std::string iovHeaderBuffer_;
    mutable ultrantor::MsgBuffer iovRenderBuffer_;
    mutable std::shared_ptr<JsonValue> jsonPtr_;
    SessionPtr sessionPtr_;
    mutable AttributesPtr attributesPtr_;
    ultrantor::InetAddress peer_;
    ultrantor::InetAddress local_;
    ultrantor::Date creationDate_;
    ultrantor::CertificatePtr peerCertificate_;
    std::unique_ptr<CacheFile> cacheFilePtr_;
    mutable std::unique_ptr<std::string> jsonParsingErrorPtr_;
    std::unique_ptr<std::string> expectPtr_;
    bool keepAlive_{true};
    bool isOnSecureConnection_{false};
    bool passThrough_{false};
    mutable std::vector<std::string> routingParams_;
    std::vector<std::string_view> routingParamViews_;
    mutable bool routingViewsPending_{false};

    ReqStreamStatus streamStatus_{ReqStreamStatus::None};
    std::function<void()> streamFinishCb_;
    RequestStreamReaderPtr streamReaderPtr_;
    std::exception_ptr streamExceptionPtr_;
    bool startProcessing_{false};
    std::weak_ptr<ultrantor::TcpConnection> connPtr_;

  protected:
    std::string content_;
    ultrantor::EventLoop *loop_;
    mutable ContentType contentType_{CT_TEXT_PLAIN};
    mutable bool flagForParsingContentType_{false};
    mutable std::string contentTypeString_;
};

using HttpRequestImplPtr = std::shared_ptr<HttpRequestImpl>;

inline void swap(HttpRequestImpl &one, HttpRequestImpl &two) noexcept
{
    one.swap(two);
}

}
