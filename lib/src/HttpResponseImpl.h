#pragma once

#include "HttpUtils.h"
#include "HttpMessageBody.h"
#include <drogon/exports.h>
#include <drogon/HttpResponse.h>
#include <drogon/utils/Utilities.h>
#include <ultrantor/net/InetAddress.h>
#include <ultrantor/utils/Date.h>
#include <ultrantor/utils/Logger.h>
#include <ultrantor/utils/MsgBuffer.h>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <atomic>
#include <unordered_map>
#include <vector>

namespace ultrantor
{
struct IoSlice;
}

namespace drogon
{
class DROGON_EXPORT HttpResponseImpl : public HttpResponse
{
    friend class HttpResponseParser;

  public:
    HttpResponseImpl() : creationDate_(ultrantor::Date::now())
    {
    }

    HttpResponseImpl(HttpStatusCode code, ContentType type)
        : statusCode_(code),
          statusMessage_(statusCodeToString(code)),
          creationDate_(ultrantor::Date::now()),
          contentType_(type),
          flagForParsingContentType_(true),
          contentTypeString_(contentTypeToMime(type))
    {
    }
    HttpResponseImpl(const HttpResponseImpl &other);
    HttpResponseImpl &operator=(const HttpResponseImpl &other);

    void setPassThrough(bool flag) override
    {
        passThrough_ = flag;
    }

    HttpStatusCode statusCode() const override
    {
        return statusCode_;
    }

    const ultrantor::Date &creationDate() const override
    {
        return creationDate_;
    }

    void setStatusCode(HttpStatusCode code) override
    {
        statusCode_ = code;
        setStatusMessage(statusCodeToString(code));
    }

    void setVersion(const Version v) override
    {
        if (version_ != v)
        {
            version_ = v;
            invalidateRenderCache();
        }
        if (version_ == Version::kHttp10)
        {
            setCloseConnectionInternal(true);
        }
    }

    Version version() const override
    {
        return version_;
    }

    const char *versionString() const override;

    void setCloseConnection(bool on) override
    {
        closeConnectionSetByUser_ = true;
        setCloseConnectionInternal(on);
    }

    bool ifCloseConnection() const override
    {
        return closeConnection_;
    }
    void setCloseConnectionInternal(bool on)
    {
        if (closeConnection_ == on)
            return;
        closeConnection_ = on;
        invalidateRenderCache();
    }
    bool closeConnectionSetByUser() const
    {
        return closeConnectionSetByUser_;
    }

    void setContentTypeCode(ContentType type) override
    {
        contentType_ = type;
        auto ct = contentTypeToMime(type);
        contentTypeString_ = std::string(ct.data(), ct.size());
        flagForParsingContentType_ = true;
    }
    ContentType contentType() const override
    {
        parseContentTypeAndString();
        return contentType_;
    }

    const std::string &getHeader(std::string key) const override
    {
        internal::lowercaseAsciiInPlace(key);
        return getHeaderBy(key);
    }

    void removeHeader(std::string key) override
    {
        internal::lowercaseAsciiInPlace(key);
        removeHeaderBy(key);
    }

    const SafeStringMap<std::string> &headers() const override
    {
        return headers_;
    }

    const std::string &getHeaderBy(const std::string &lowerKey) const
    {
        static const std::string defaultVal;
        auto iter = headers_.find(lowerKey);
        if (iter == headers_.end())
        {
            return defaultVal;
        }
        return iter->second;
    }

    void removeHeaderBy(const std::string &lowerKey)
    {
        invalidateRenderCache();
        headers_.erase(lowerKey);
    }

    void addHeader(std::string field, const std::string &value) override
    {
        if (!isValidHeader(field, value))
            return;
        invalidateRenderCache();
        internal::lowercaseAsciiInPlace(field);
        headers_[std::move(field)] = value;
    }

    void addHeader(std::string field, std::string &&value) override
    {
        if (!isValidHeader(field, value))
            return;
        invalidateRenderCache();
        internal::lowercaseAsciiInPlace(field);
        headers_[std::move(field)] = std::move(value);
    }

    bool addHeader(std::string_view line);

    void addCookie(const std::string &key, const std::string &value) override
    {
        if (!isValidCookie(key, value))
            return;
        invalidateRenderCache();
        cookies_[key] = Cookie(key, value);
    }

    void addCookie(const Cookie &cookie) override
    {
        if (!isValidCookie(cookie))
            return;
        invalidateRenderCache();
        cookies_[cookie.key()] = cookie;
    }

    void addCookie(Cookie &&cookie) override
    {
        if (!isValidCookie(cookie))
            return;
        invalidateRenderCache();
        cookies_[cookie.key()] = std::move(cookie);
    }

    const Cookie &getCookie(const std::string &key) const override
    {
        static const Cookie defaultCookie;
        auto it = cookies_.find(key);
        if (it != cookies_.end())
        {
            return it->second;
        }
        return defaultCookie;
    }

    const SafeStringMap<Cookie> &cookies() const override
    {
        return cookies_;
    }

    void removeCookie(const std::string &key) override
    {
        cookies_.erase(key);
    }

    void setBody(const std::string &body) override
    {
        bodyPtr_ = std::make_shared<HttpMessageStringBody>(body);
        if (passThrough_)
        {
            addHeader("content-length", std::to_string(bodyPtr_->length()));
        }
    }

    void setBody(std::string &&body) override
    {
        bodyPtr_ = std::make_shared<HttpMessageStringBody>(std::move(body));
        if (passThrough_)
        {
            addHeader("content-length", std::to_string(bodyPtr_->length()));
        }
    }

    void redirect(const std::string &url)
    {
        if (!isValidHeader("location", url))
            return;
        invalidateRenderCache();
        headers_["location"] = url;
    }

    std::shared_ptr<ultrantor::MsgBuffer> renderToBuffer();
    void renderToBuffer(ultrantor::MsgBuffer &buffer);
    std::shared_ptr<ultrantor::MsgBuffer> renderHeaderForHeadMethod();
    void renderHeaderForHeadMethod(ultrantor::MsgBuffer &buffer);
    void appendToIovecs(std::vector<ultrantor::IoSlice> &out);
    size_t appendToIovecs(ultrantor::IoSlice *out, size_t capacity);
    void clear() override;

    void setExpiredTime(ssize_t expiredTime) override
    {
        expriedTime_ = expiredTime;
        datePos_ = std::string::npos;
        if (expriedTime_ < 0)
        {
            httpString_.reset();
            if (version_ == Version::kHttp10)
                fullHeaderString_.reset();
        }
    }

    ssize_t expiredTime() const override
    {
        return expriedTime_;
    }

    const char *getBodyData() const override
    {
        if (!flagForSerializingJson_ && jsonPtr_)
        {
            generateBodyFromJson();
        }
        else if (!bodyPtr_)
        {
            return nullptr;
        }
        return bodyPtr_->data();
    }

    size_t getBodyLength() const override
    {
        if (bodyPtr_)
            return bodyPtr_->length();
        return 0;
    }

    void swap(HttpResponseImpl &that) noexcept;
    void parseJson() const;

    const std::shared_ptr<JsonValue> &jsonObject() const override
    {
        if (!flagForParsingJson_)
        {
            flagForParsingJson_ = true;
            parseJson();
        }
        return jsonPtr_;
    }

    const std::string &getJsonError() const override
    {
        static const std::string none;
        if (jsonParsingErrorPtr_)
            return *jsonParsingErrorPtr_;
        return none;
    }

    void setJsonObject(const JsonValue &pJson)
    {
        flagForParsingJson_ = true;
        flagForSerializingJson_ = false;
        jsonPtr_ = std::make_shared<JsonValue>(pJson);
    }

    void setJsonObject(JsonValue &&pJson)
    {
        flagForParsingJson_ = true;
        flagForSerializingJson_ = false;
        jsonPtr_ = std::make_shared<JsonValue>(std::move(pJson));
    }

    bool shouldBeCompressed() const;
    void generateBodyFromJson() const;

    const std::string &sendfileName() const override
    {
        return sendfileName_;
    }

    const SendfileRange &sendfileRange() const override
    {
        return sendfileRange_;
    }

    const ultrantor::CertificatePtr &peerCertificate() const override
    {
        return peerCertificate_;
    }

    void setPeerCertificate(const ultrantor::CertificatePtr &cert)
    {
        peerCertificate_ = cert;
    }

    void setSendfile(const std::string &filename);
    void setSendfileFd(int fd);
    void closeSendfileFd();
    void dupSendfileFdFrom(const HttpResponseImpl &other);
    int sendfileFd() const
    {
        return sendfileFd_;
    }

    void setSendfileRange(size_t offset, size_t len)
    {
        sendfileRange_.first = offset;
        sendfileRange_.second = len;
    }

    const std::function<std::size_t(char *, std::size_t)> &streamCallback()
        const override
    {
        return streamCallback_;
    }

    void setStreamCallback(
        const std::function<std::size_t(char *, std::size_t)> &callback)
    {
        streamCallback_ = callback;
    }

    const std::function<void(ResponseStreamPtr)> &asyncStreamCallback()
        const override
    {
        return asyncStreamCallback_;
    }

    void setAsyncStreamCallback(
        const std::function<void(ResponseStreamPtr)> &callback,
        bool disableKickoffTimeout)
    {
        asyncStreamCallback_ = callback;
        asyncStreamDisableKickoff_ = disableKickoffTimeout;
    }

    bool asyncStreamKickoffDisabled() const
    {
        return asyncStreamDisableKickoff_;
    }

    void makeHeaderString()
    {
        fullHeaderString_ = std::make_shared<ultrantor::MsgBuffer>(128);
        makeHeaderString(*fullHeaderString_);
    }

    std::string contentTypeString() const override
    {
        parseContentTypeAndString();
        return contentTypeString_;
    }

    // Used by the ultrantor binding to serialize through
    // ultrantor::http::HttpResponseWriter instead of renderToBuffer().
    std::string_view statusMessage() const
    {
        return statusMessage_;
    }

    bool passThrough() const
    {
        return passThrough_;
    }

    void gunzip()
    {
        if (bodyPtr_)
        {
            auto gunzipBody =
                utils::gzipDecompress(bodyPtr_->data(), bodyPtr_->length());
            removeHeaderBy("content-encoding");
            bodyPtr_ =
                std::make_shared<HttpMessageStringBody>(std::move(gunzipBody));
            addHeader("content-length", std::to_string(bodyPtr_->length()));
        }
    }
    bool gunzipLimited(std::size_t maxOutputSize)
    {
        if (!bodyPtr_)
            return true;
        std::string decoded;
        if (!utils::gzipDecompressLimited(bodyPtr_->data(),
                                          bodyPtr_->length(),
                                          maxOutputSize,
                                          decoded))
            return false;
        removeHeaderBy("content-encoding");
        bodyPtr_ =
            std::make_shared<HttpMessageStringBody>(std::move(decoded));
        addHeader("content-length", std::to_string(bodyPtr_->length()));
        return true;
    }

    bool contentLengthIsAllowed() const
    {
        int statusCode =
            customStatusCode_ >= 0 ? customStatusCode_ : statusCode_;
        // 1xx (neither >=200 nor <100) and 204/304 carry no body; RFC 9110
        // also forbids Content-Length on 304.
        return (statusCode >= k200OK || statusCode < k100Continue) &&
               statusCode != k204NoContent &&
               statusCode != k304NotModified;
    }
#ifdef USE_BROTLI
    void brDecompress()
    {
        if (bodyPtr_)
        {
            auto gunzipBody =
                utils::brotliDecompress(bodyPtr_->data(), bodyPtr_->length());
            removeHeaderBy("content-encoding");
            bodyPtr_ =
                std::make_shared<HttpMessageStringBody>(std::move(gunzipBody));
            addHeader("content-length", std::to_string(bodyPtr_->length()));
        }
    }

    bool brDecompressLimited(std::size_t maxOutputSize)
    {
        if (!bodyPtr_)
            return true;
        std::string decoded;
        if (!utils::brotliDecompressLimited(bodyPtr_->data(),
                                            bodyPtr_->length(),
                                            maxOutputSize,
                                            decoded))
            return false;
        removeHeaderBy("content-encoding");
        bodyPtr_ =
            std::make_shared<HttpMessageStringBody>(std::move(decoded));
        addHeader("content-length", std::to_string(bodyPtr_->length()));
        return true;
    }
#endif
#ifdef USE_ZSTD
    void zstdDecompress()
    {
        if (bodyPtr_)
        {
            auto decompressed =
                utils::zstdDecompress(bodyPtr_->data(), bodyPtr_->length());
            removeHeaderBy("content-encoding");
            bodyPtr_ = std::make_shared<HttpMessageStringBody>(
                std::move(decompressed));
            addHeader("content-length", std::to_string(bodyPtr_->length()));
        }
    }

    bool zstdDecompressLimited(std::size_t maxOutputSize)
    {
        if (!bodyPtr_)
            return true;
        std::string decoded;
        if (!utils::zstdDecompressLimited(bodyPtr_->data(),
                                          bodyPtr_->length(),
                                          maxOutputSize,
                                          decoded))
            return false;
        removeHeaderBy("content-encoding");
        bodyPtr_ =
            std::make_shared<HttpMessageStringBody>(std::move(decoded));
        addHeader("content-length", std::to_string(bodyPtr_->length()));
        return true;
    }
#endif
    ~HttpResponseImpl() override;

  protected:
    void makeHeaderString(ultrantor::MsgBuffer &headerString);
    void appendCookiesToBuffer(ultrantor::MsgBuffer &buffer);

    void parseContentTypeAndString() const
    {
        if (!flagForParsingContentType_)
        {
            flagForParsingContentType_ = true;
            auto &contentTypeString = getHeaderBy("content-type");
            if (contentTypeString == "")
            {
                contentType_ = CT_NONE;
            }
            else
            {
                contentType_ = parseContentType(
                    internal::headerValueBeforeParameters(contentTypeString));

                if (contentType_ == CT_NONE)
                    contentType_ = CT_CUSTOM;
                contentTypeString_ = contentTypeString;
            }
        }
    }

  private:
    bool allowCompression_{true};

    void setAllowCompression(bool allow) override;

    bool allowCompression() const override;

    void setBody(const char *body, size_t len) override
    {
        bodyPtr_ = std::make_shared<HttpMessageStringViewBody>(body, len);
        if (passThrough_)
        {
            addHeader("content-length", std::to_string(bodyPtr_->length()));
        }
    }

    void setContentTypeCodeAndCustomString(ContentType type,
                                           const char *typeString,
                                           size_t typeStringLength) override
    {
        contentType_ = type;
        flagForParsingContentType_ = true;

        std::string_view sv(typeString, typeStringLength);
        bool haveHeader = sv.find("content-type: ") == 0;
        bool haveCRLF = sv.rfind("\r\n") == sv.size() - 2;

        size_t endOffset = 0;
        if (haveHeader)
            endOffset += 14;
        if (haveCRLF)
            endOffset += 2;
        setContentType(std::string_view{typeString + (haveHeader ? 14 : 0),
                                        typeStringLength - endOffset});
    }

    void setContentTypeString(const char *typeString,
                              size_t typeStringLength) override;

    void setCustomStatusCode(int code,
                             const char *message,
                             size_t messageLength) override
    {
        assert(code >= 0);
        customStatusCode_ = code;
        if (messageLength != 0 &&
            !isValidHeader("status",
                           std::string_view{message, messageLength}))
        {
            LOG_ERROR << "Invalid characters in status message, ignored";
            return;
        }
        if (messageLength != 0)
        {
            ownedStatusMessage_ =
                std::make_shared<std::string>(message, messageLength);
            statusMessage_ = *ownedStatusMessage_;
        }
        else
        {
            ownedStatusMessage_.reset();
            statusMessage_ = std::string_view{};
        }
    }
    void invalidateRenderCache()
    {
        fullHeaderString_.reset();
        httpString_.reset();
        iovHeaderBuffer_.retrieveAll();
        datePos_ = static_cast<size_t>(-1);
        httpStringDate_ = -1;
    }

    SafeStringMap<std::string> headers_;
    SafeStringMap<Cookie> cookies_;

    int customStatusCode_{-1};
    HttpStatusCode statusCode_{kUnknown};
    std::string_view statusMessage_;
    std::shared_ptr<std::string> ownedStatusMessage_;

    ultrantor::Date creationDate_;
    Version version_{Version::kHttp11};
    bool closeConnection_{false};
    bool closeConnectionSetByUser_{false};
    mutable std::shared_ptr<HttpMessageBody> bodyPtr_;
    ssize_t expriedTime_{-1};
    std::string sendfileName_;
    int sendfileFd_{-1};
    SendfileRange sendfileRange_{0, 0};
    std::function<std::size_t(char *, std::size_t)> streamCallback_;
    std::function<void(ResponseStreamPtr)> asyncStreamCallback_;
    bool asyncStreamDisableKickoff_{false};

    mutable std::shared_ptr<JsonValue> jsonPtr_;

    std::shared_ptr<ultrantor::MsgBuffer> fullHeaderString_;
    ultrantor::MsgBuffer iovHeaderBuffer_;
    ultrantor::CertificatePtr peerCertificate_;
    mutable std::shared_ptr<ultrantor::MsgBuffer> httpString_;
    mutable size_t datePos_{static_cast<size_t>(-1)};
    mutable int64_t httpStringDate_{-1};
    mutable bool flagForParsingJson_{false};
    mutable bool flagForSerializingJson_{true};
    mutable ContentType contentType_{CT_TEXT_PLAIN};
    mutable bool flagForParsingContentType_{false};
    mutable std::shared_ptr<std::string> jsonParsingErrorPtr_;
    mutable std::string contentTypeString_{"text/html; charset=utf-8"};
    bool passThrough_{false};

    void setContentType(const std::string_view &contentType)
    {
        if (!isValidHeader("content-type", contentType))
        {
            LOG_ERROR << "Invalid characters in content-type, ignored";
            return;
        }
        contentTypeString_ =
            std::string(contentType.data(), contentType.size());
    }

    void setStatusMessage(const std::string_view &message)
    {
        if (!isValidHeader("status", message))
        {
            LOG_ERROR << "Invalid characters in status message, ignored";
            return;
        }
        statusMessage_ = message;
    }
};

using HttpResponseImplPtr = std::shared_ptr<HttpResponseImpl>;

inline void swap(HttpResponseImpl &one, HttpResponseImpl &two) noexcept
{
    one.swap(two);
}

}
