#include "HttpRequestImpl.h"
#include "HttpFileUploadRequest.h"
#include "HttpAppFrameworkImpl.h"
#include "HttpUtils.h"
#include "JsonicBridge.h"

#include <drogon/utils/Utilities.h>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#ifndef _WIN32
#include <unistd.h>
#endif

#include <zlib.h>
#ifdef USE_BROTLI
#include <brotli/decode.h>
#endif
#ifdef USE_ZSTD
#include <zstd.h>
#endif

using namespace drogon;

namespace
{
bool containsForbiddenCtl(std::string_view str, bool allowTab) noexcept
{
    const char *p = str.data();
    const std::size_t n = str.size();
    std::size_t i = 0;
    constexpr std::uint64_t kOnes = 0x0101010101010101ULL;
    constexpr std::uint64_t kHigh = 0x8080808080808080ULL;
    constexpr std::uint64_t kDelMask = 0x7F7F7F7F7F7F7F7FULL;
    while (i + 8 <= n)
    {
        std::uint64_t w = 0;
        std::memcpy(&w, p + i, sizeof(w));
        const std::uint64_t hasLt20 = (w - kOnes * 0x20ULL) & ~w & kHigh;
        const std::uint64_t xDel = w ^ kDelMask;
        const std::uint64_t hasDel = (xDel - kOnes) & ~xDel & kHigh;
        if (hasLt20 != 0 || hasDel != 0)
        {
            if (!allowTab)
                return true;
            for (std::size_t j = 0; j < 8; ++j)
            {
                const unsigned char c = static_cast<unsigned char>(p[i + j]);
                if ((c < 0x20 && c != '\t') || c == 0x7F)
                    return true;
            }
        }
        i += 8;
    }
    for (; i < n; ++i)
    {
        const unsigned char c = static_cast<unsigned char>(p[i]);
        if ((c < 0x20 && (!allowTab || c != '\t')) || c == 0x7F)
            return true;
    }
    return false;
}
std::string decodeParameterPart(std::string_view value)
{
    if (!utils::needUrlDecoding(value.data(), value.data() + value.size()))
        return std::string(value);
    return utils::urlDecode(value.data(), value.data() + value.size());
}
void appendMultipartQuotedValue(std::string &out, std::string_view raw)
{
    for (const unsigned char c : raw)
    {
        if (c == '"' || c == '\\')
        {
            out.push_back('\\');
            out.push_back(static_cast<char>(c));
        }
        else if (c < 0x20 || c == 0x7F)
        {
            out.push_back('_');
        }
        else
        {
            out.push_back(static_cast<char>(c));
        }
    }
}
}

void HttpRequestImpl::parseJson() const
{
    auto input = contentView();
    if (input.empty())
        return;
    // contentType() forces the (now case-insensitive) parse of the header;
    // the substring check is a case-insensitive fallback.
    if (contentType() == CT_APPLICATION_JSON ||
        internal::containsIgnoreCase(findHeaderView("content-type"),
                                     "application/json"))
    {
        jsonPtr_ = std::make_shared<JsonValue>();
        drogon::detail::JsonicParseOptions options;
        const size_t stackLimit = drogon::app().getJsonParserStackLimit();
        if (stackLimit != 0)
        {
            options.maxDepth = stackLimit;
        }
        JsonValue value;
        std::string error;
        if (drogon::detail::tryParseJsonFast(input, value, &error, options))
        {
            *jsonPtr_ = std::move(value);
            jsonParsingErrorPtr_.reset();
            return;
        }
        LOG_DEBUG << error;
        jsonPtr_.reset();
        jsonParsingErrorPtr_ =
            std::make_unique<std::string>(std::move(error));
    }
    else
    {
        jsonPtr_.reset();
        jsonParsingErrorPtr_ =
            std::make_unique<std::string>("content type error");
    }
}

void HttpRequestImpl::parseParameters() const
{
    auto input = queryView();
    if (!input.empty())
    {
        std::string_view::size_type pos = 0;
        while (pos < input.length() &&
               (input[pos] == '?' ||
                isspace(static_cast<unsigned char>(input[pos]))))
        {
            ++pos;
        }
        auto value = input.substr(pos);
        while ((pos = value.find('&')) != std::string_view::npos)
        {
            auto coo = value.substr(0, pos);
            auto epos = coo.find('=');
            if (epos != std::string_view::npos)
            {
                auto key = coo.substr(0, epos);
                std::string_view::size_type cpos = 0;
                while (cpos < key.length() &&
                       isspace(static_cast<unsigned char>(key[cpos])))
                    ++cpos;
                key.remove_prefix(cpos);
                auto pvalue = coo.substr(epos + 1);
                parameters_[decodeParameterPart(key)] = decodeParameterPart(pvalue);
            }
            else
            {
                parameters_[decodeParameterPart(coo)];
            }
            value.remove_prefix(pos + 1);
        }
        if (value.length() > 0)
        {
            auto &coo = value;
            auto epos = coo.find('=');
            if (epos != std::string_view::npos)
            {
                auto key = coo.substr(0, epos);
                std::string_view::size_type cpos = 0;
                while (cpos < key.length() &&
                       isspace(static_cast<unsigned char>(key[cpos])))
                    ++cpos;
                key.remove_prefix(cpos);
                auto pvalue = coo.substr(epos + 1);
                parameters_[decodeParameterPart(key)] = decodeParameterPart(pvalue);
            }
            else
            {
                parameters_[decodeParameterPart(coo)];
            }
        }
    }

    input = contentView();
    if (input.empty())
        return;
    const auto contentTypeHeader = findHeaderView("content-type");
    constexpr std::string_view kFormContentType{
        "application/x-www-form-urlencoded"};
    bool isFormContent = contentTypeHeader.empty() ||
                         contentTypeHeader.find(kFormContentType) !=
                             std::string::npos;
    if (!isFormContent)
    {
        char *typeBuffer = static_cast<char *>(
            arena_.allocate(contentTypeHeader.size()));
        std::memcpy(typeBuffer,
                    contentTypeHeader.data(),
                    contentTypeHeader.size());
        for (size_t i = 0; i < contentTypeHeader.size(); ++i)
        {
            typeBuffer[i] = static_cast<char>(
                tolower(static_cast<unsigned char>(typeBuffer[i])));
        }
        const std::string_view type(typeBuffer, contentTypeHeader.size());
        isFormContent =
            type.find(kFormContentType) != std::string_view::npos;
    }
    if (isFormContent)
    {
        std::string_view::size_type pos = 0;
        while (pos < input.length() &&
               (input[pos] == '?' ||
                isspace(static_cast<unsigned char>(input[pos]))))
        {
            ++pos;
        }
        auto value = input.substr(pos);
        while ((pos = value.find('&')) != std::string_view::npos)
        {
            auto coo = value.substr(0, pos);
            auto epos = coo.find('=');
            if (epos != std::string_view::npos)
            {
                auto key = coo.substr(0, epos);
                std::string_view::size_type cpos = 0;
                while (cpos < key.length() &&
                       isspace(static_cast<unsigned char>(key[cpos])))
                    ++cpos;
                key.remove_prefix(cpos);
                auto pvalue = coo.substr(epos + 1);
                parameters_[decodeParameterPart(key)] = decodeParameterPart(pvalue);
            }
            else
            {
                parameters_[decodeParameterPart(coo)];
            }
            value.remove_prefix(pos + 1);
        }
        if (value.length() > 0)
        {
            auto &coo = value;
            auto epos = coo.find('=');
            if (epos != std::string_view::npos)
            {
                auto key = coo.substr(0, epos);
                std::string_view::size_type cpos = 0;
                while (cpos < key.length() &&
                       isspace(static_cast<unsigned char>(key[cpos])))
                    ++cpos;
                key.remove_prefix(cpos);
                auto pvalue = coo.substr(epos + 1);
                parameters_[decodeParameterPart(key)] = decodeParameterPart(pvalue);
            }
            else
            {
                parameters_[decodeParameterPart(coo)];
            }
        }
    }
}

void HttpRequestImpl::appendToBuffer(
    ultrantor::MsgBuffer *output,
    std::string_view proxyTargetAuthority,
    bool tunneled,
    const std::string *proxyAuthorization) const
{
    materializeHeaders();
    materializeCookies();
    if (containsForbiddenCtl(path_, false) ||
        containsForbiddenCtl(query_, false) ||
        containsForbiddenCtl(proxyTargetAuthority, false))
        return;
    for (auto it = headers_.begin(); it != headers_.end(); ++it)
    {
        if (containsForbiddenCtl(it->first, false) ||
            containsForbiddenCtl(it->second, true))
            return;
    }
    for (auto it = cookies_.begin(); it != cookies_.end(); ++it)
    {
        if (containsForbiddenCtl(it->first, false) ||
            containsForbiddenCtl(it->second, false))
            return;
    }
    switch (method_)
    {
        case Get:
            output->append("GET ");
            break;
        case Post:
            output->append("POST ");
            break;
        case Head:
            output->append("HEAD ");
            break;
        case Put:
            output->append("PUT ");
            break;
        case Delete:
            output->append("DELETE ");
            break;
        case Options:
            output->append("OPTIONS ");
            break;
        case Patch:
            output->append("PATCH ");
            break;
        case Propfind:
            output->append("PROPFIND ");
            break;
        case Mkcol:
            output->append("MKCOL ");
            break;
        case Copy:
            output->append("COPY ");
            break;
        case Move:
            output->append("MOVE ");
            break;
        default:
            return;
    }

    if (!proxyTargetAuthority.empty())
    {
        output->append("http://");
        output->append(proxyTargetAuthority.data(),
                       proxyTargetAuthority.size());
    }

    if (path_.empty())
    {
        output->append("/");
    }
    else if (proxyTargetAuthority.empty() || method_ != Options || path_ != "*")
    {
        if (!proxyTargetAuthority.empty() && path_.front() != '/')
            output->append("/");
        if (pathEncode_)
        {
            output->append(utils::urlEncodePath(path_));
        }
        else
        {
            output->append(path_);
        }
    }

    std::string content;
    if (!query_.empty())
    {
        output->append("?");
        output->append(query_);
    }
    if (!passThrough_ && !parameters_.empty() &&
        contentType_ != CT_MULTIPART_FORM_DATA)
    {
        if (contentType_ != CT_APPLICATION_X_FORM)
        {
            auto ret = std::find(output->peek(),
                                 (const char *)output->beginWrite(),
                                 '?');
            if (ret != output->beginWrite())
            {
                if (ret != output->beginWrite() - 1)
                {
                    output->append("&");
                }
            }
            else
            {
                output->append("?");
            }
            bool first = true;
            for (auto const &p : parameters_)
            {
                if (!first)
                {
                    output->append("&");
                }
                first = false;
                const std::string_view encKey = arena_.copyString(
                    utils::urlEncodeComponent(p.first));
                output->append(encKey.data(), encKey.size());
                output->append("=");
                const std::string_view encVal = arena_.copyString(
                    utils::urlEncodeComponent(p.second));
                output->append(encVal.data(), encVal.size());
            }
        }
        else
        {
            for (auto const &p : parameters_)
            {
                content.append(utils::urlEncodeComponent(p.first));
                content.append("=");
                content.append(utils::urlEncodeComponent(p.second));
                content.append("&");
            }
            content.resize(content.length() - 1);
        }
    }

    output->append(" ");
    if (version_ == Version::kHttp11)
    {
        output->append("HTTP/1.1");
    }
    else if (version_ == Version::kHttp10)
    {
        output->append("HTTP/1.0");
    }
    else
    {
        return;
    }
    output->append("\r\n");

    if (!passThrough_ && contentType_ == CT_MULTIPART_FORM_DATA)
    {
        auto mReq = dynamic_cast<const HttpFileUploadRequest *>(this);
        if (mReq)
        {
            for (auto &param : mReq->getParameters())
            {
                content.append("--");
                content.append(mReq->boundary());
                content.append("\r\n");
                content.append("content-disposition: form-data; name=\"");
                appendMultipartQuotedValue(content, param.first);
                content.append("\"\r\n\r\n");
                content.append(param.second);
                content.append("\r\n");
            }
            for (auto &file : mReq->files())
            {
                content.append("--");
                content.append(mReq->boundary());
                content.append("\r\n");
                content.append("content-disposition: form-data; name=\"");
                appendMultipartQuotedValue(content, file.itemName());
                content.append("\"; filename=\"");
                appendMultipartQuotedValue(content, file.fileName());
                content.append("\"");
                if (file.contentType() != CT_NONE)
                {
                    content.append("\r\n");

                    auto &type = contentTypeToMime(file.contentType());
                    content.append("content-type: ");
                    content.append(type.data(), type.length());
                }
                content.append("\r\n\r\n");

                if (file.data() && file.dataLength() > 0)
                {
                    content.append((const char *)file.data(),
                                   file.dataLength());
                }
                else
                {
                    std::ifstream infile(utils::toNativePath(file.path()),
                                         std::ifstream::binary);
                    if (!infile)
                    {
                        LOG_ERROR << file.path() << " not found";
                    }
                    else
                    {
                        std::streambuf *pbuf = infile.rdbuf();
                        std::streamsize filesize =
                            pbuf->pubseekoff(0, infile.end);
                        pbuf->pubseekoff(0, infile.beg);
                        std::string str;
                        str.resize(filesize);
                        pbuf->sgetn(&str[0], filesize);
                        content.append(std::move(str));
                    }
                }
                content.append("\r\n");
            }
            content.append("--");
            content.append(mReq->boundary());
            content.append("--");
        }
    }
    std::string_view cachedBody;
    if (cacheFilePtr_)
    {
        cachedBody = cacheFilePtr_->getStringView();
    }
    assert(!(!content.empty() && !content_.empty()));
    assert(!(!content.empty() && !cachedBody.empty()));
    assert(!(!content_.empty() && !cachedBody.empty()));
    if (!passThrough_)
    {
        if (!content.empty() || !content_.empty() || !cachedBody.empty())
        {
            char numBuf[32];
            const auto numResult = std::to_chars(
                numBuf,
                numBuf + sizeof(numBuf),
                content.length() + content_.length() + cachedBody.length());
            output->append("content-length: ");
            output->append(numBuf,
                           static_cast<size_t>(numResult.ptr - numBuf));
            output->append("\r\n");
            if (contentTypeString_.empty())
            {
                auto &type = contentTypeToMime(contentType_);
                output->append("content-type: ");
                output->append(type.data(), type.length());
                output->append("\r\n");
            }
        }
        else if (method_ == Post || method_ == Put || method_ == Options ||
                 method_ == Patch)
        {
            output->append("content-length: 0\r\n", 19);
        }
        if (!contentTypeString_.empty())
        {
            output->append("content-type: ");
            output->append(contentTypeString_);
            output->append("\r\n");
        }
    }
    for (auto it = headers_.begin(); it != headers_.end(); ++it)
    {
        if (tunneled && it->first == "proxy-authorization")
            continue;
        output->append(it->first);
        output->append(": ");
        if (!proxyTargetAuthority.empty() && it->first == "host")
            output->append(proxyTargetAuthority.data(),
                           proxyTargetAuthority.size());
        else
            output->append(it->second);
        output->append("\r\n");
    }
    if (proxyAuthorization &&
        headers_.find(std::string_view{"proxy-authorization"}) ==
            headers_.end() &&
        isValidHeader("proxy-authorization", *proxyAuthorization))
    {
        output->append("proxy-authorization: ");
        output->append(*proxyAuthorization);
        output->append("\r\n");
    }
    if (cookies_.size() > 0)
    {
        output->append("cookie: ");
        for (auto it = cookies_.begin(); it != cookies_.end(); ++it)
        {
            output->append(it->first);
            output->append("=");
            output->append(it->second);
            output->append(";");
        }
        output->unwrite(1);
        output->append("\r\n");
    }

    output->append("\r\n");
    if (!content.empty())
        output->append(content);
    if (!content_.empty())
        output->append(content_);
    if (!cachedBody.empty())
        output->append(cachedBody.data(), cachedBody.length());
}

void HttpRequestImpl::appendToIovecs(
    std::vector<ultrantor::IoSlice> &out) const
{
    materializeHeaders();
    materializeCookies();
    std::string_view bodySlice;
    if (cacheFilePtr_)
        bodySlice = cacheFilePtr_->getStringView();
    else
        bodySlice = content_;
    const bool multipartGenerated =
        !passThrough_ && contentType_ == CT_MULTIPART_FORM_DATA &&
        dynamic_cast<const HttpFileUploadRequest *>(this) != nullptr;
    const bool formGenerated = !passThrough_ && !parameters_.empty() &&
                               contentType_ == CT_APPLICATION_X_FORM;
    if (multipartGenerated || formGenerated || isStreamMode())
    {
        iovRenderBuffer_.retrieveAll();
        appendToBuffer(&iovRenderBuffer_);
        if (iovRenderBuffer_.readableBytes() > 0)
        {
            out.push_back(ultrantor::IoSlice{iovRenderBuffer_.peek(),
                                           iovRenderBuffer_.readableBytes()});
        }
        return;
    }
    if (containsForbiddenCtl(path_, false) ||
        containsForbiddenCtl(query_, false))
        return;
    for (auto it = headers_.begin(); it != headers_.end(); ++it)
    {
        if (containsForbiddenCtl(it->first, false) ||
            containsForbiddenCtl(it->second, true))
            return;
    }
    for (auto it = cookies_.begin(); it != cookies_.end(); ++it)
    {
        if (containsForbiddenCtl(it->first, false) ||
            containsForbiddenCtl(it->second, false))
            return;
    }
    const char *methodToken = methodString();
    if (std::string_view(methodToken) == "UNKNOWN")
        return;
    std::string &header = iovHeaderBuffer_;
    header.clear();
    if (header.capacity() < 256)
        header.reserve(256);
    header.append(methodToken);
    header.push_back(' ');
    if (path_.empty())
    {
        header.push_back('/');
    }
    else if (pathEncode_)
    {
        header.append(utils::urlEncodePath(path_));
    }
    else
    {
        header.append(path_);
    }
    if (!query_.empty())
    {
        header.push_back('?');
        header.append(query_);
    }
    if (!passThrough_ && !parameters_.empty() &&
        contentType_ != CT_MULTIPART_FORM_DATA &&
        contentType_ != CT_APPLICATION_X_FORM)
    {
        const size_t questionPos = header.find('?');
        if (questionPos == std::string::npos)
        {
            header.push_back('?');
        }
        else if (questionPos != header.size() - 1)
        {
            header.push_back('&');
        }
        bool first = true;
        for (auto const &para : parameters_)
        {
            if (!first)
                header.push_back('&');
            first = false;
            const std::string_view encKey =
                arena_.copyString(utils::urlEncodeComponent(para.first));
            header.append(encKey.data(), encKey.size());
            header.push_back('=');
            const std::string_view encVal =
                arena_.copyString(utils::urlEncodeComponent(para.second));
            header.append(encVal.data(), encVal.size());
        }
    }
    header.push_back(' ');
    if (version_ == Version::kHttp11)
    {
        header.append("HTTP/1.1");
    }
    else if (version_ == Version::kHttp10)
    {
        header.append("HTTP/1.0");
    }
    else
    {
        header.clear();
        return;
    }
    header.append("\r\n");
    if (!passThrough_)
    {
        if (!bodySlice.empty())
        {
            char numBuf[32];
            const auto numResult = std::to_chars(numBuf,
                                                 numBuf + sizeof(numBuf),
                                                 bodySlice.size());
            header.append("content-length: ");
            header.append(numBuf,
                          static_cast<size_t>(numResult.ptr - numBuf));
            header.append("\r\n");
            if (contentTypeString_.empty())
            {
                auto &type = contentTypeToMime(contentType_);
                header.append("content-type: ");
                header.append(type.data(), type.length());
                header.append("\r\n");
            }
        }
        else if (method_ == Post || method_ == Put || method_ == Options ||
                 method_ == Patch)
        {
            header.append("content-length: 0\r\n");
        }
        if (!contentTypeString_.empty())
        {
            header.append("content-type: ");
            header.append(contentTypeString_);
            header.append("\r\n");
        }
    }
    for (auto it = headers_.begin(); it != headers_.end(); ++it)
    {
        header.append(it->first);
        header.append(": ");
        header.append(it->second);
        header.append("\r\n");
    }
    if (!cookies_.empty())
    {
        header.append("cookie: ");
        for (auto it = cookies_.begin(); it != cookies_.end(); ++it)
        {
            header.append(it->first);
            header.push_back('=');
            header.append(it->second);
            header.push_back(';');
        }
        header.pop_back();
        header.append("\r\n");
    }
    header.append("\r\n");
    out.push_back(
        ultrantor::IoSlice{header.data(), header.size()});
    if (!bodySlice.empty())
    {
        out.push_back(
            ultrantor::IoSlice{bodySlice.data(), bodySlice.size()});
    }
}

static uint32_t headerNameHashLowered(std::string_view name)
{
    uint32_t hash = 2166136261u;
    for (const unsigned char c : name)
    {
        hash ^= static_cast<unsigned char>(internal::asciiToLowerChar(c));
        hash *= 16777619u;
    }
    return hash;
}

static bool headerNameEqualsLowered(std::string_view storedLowered,
                                    std::string_view key)
{
    if (storedLowered.size() != key.size())
        return false;
    for (size_t i = 0; i < key.size(); ++i)
    {
        if (storedLowered[i] != internal::asciiToLowerChar(
                                     static_cast<unsigned char>(key[i])))
            return false;
    }
    return true;
}

void HttpRequestImpl::materializeHeaders() const
{
    if (headersMaterialized_)
        return;
    for (const auto &view : headerViews_)
    {
        headers_.emplace(std::string(view.name), std::string(view.value));
    }
    headerViews_.clear();
    headerViewIndex_.clear();
    headerViewIndexReady_ = false;
    headersMaterialized_ = true;
}

void HttpRequestImpl::ensureHeaderViewIndex() const
{
    headerViewIndex_.clear();
    headerViewIndex_.reserve(headerViews_.size());
    for (std::size_t i = 0; i < headerViews_.size(); ++i)
    {
        headerViewIndex_.emplace_back(headerViews_[i].hash,
                                      static_cast<uint32_t>(i));
    }
    std::sort(headerViewIndex_.begin(),
              headerViewIndex_.end(),
              [](const auto &lhs, const auto &rhs) {
                  return lhs.first < rhs.first;
              });
    headerViewIndexReady_ = true;
}

std::string_view HttpRequestImpl::findHeaderView(
    std::string_view lowerField) const
{
    if (!headersMaterialized_)
    {
        if (!headerViewIndexReady_)
            ensureHeaderViewIndex();
        const uint32_t hash = headerNameHashLowered(lowerField);
        auto it = std::lower_bound(
            headerViewIndex_.begin(),
            headerViewIndex_.end(),
            hash,
            [](const auto &entry, uint32_t h) { return entry.first < h; });
        for (; it != headerViewIndex_.end() && it->first == hash; ++it)
        {
            const auto &view = headerViews_[it->second];
            if (headerNameEqualsLowered(view.name, lowerField))
                return view.value;
        }
        return std::string_view{};
    }
    bool alreadyLower = true;
    for (const unsigned char c : lowerField)
    {
        if (internal::asciiToLowerChar(c) != static_cast<char>(c))
        {
            alreadyLower = false;
            break;
        }
    }
    if (alreadyLower)
    {
        auto it = headers_.find(lowerField);
        return it != headers_.end() ? it->second : std::string_view{};
    }
    for (auto it = headers_.begin(); it != headers_.end(); ++it)
    {
        if (headerNameEqualsLowered(it->first, lowerField))
            return it->second;
    }
    return std::string_view{};
}

void HttpRequestImpl::materializeCookies() const
{
    if (cookiesMaterialized_)
        return;
    cookiesMaterialized_ = true;
    if (cookieViewPending_)
    {
        const auto pending = cookieHeaderView_;
        cookieViewPending_ = false;
        cookieHeaderView_ = {};
        parseCookieHeader(pending);
    }
}

void HttpRequestImpl::storeCookieHeader(std::string_view value) const
{
    if (cookiesMaterialized_)
    {
        parseCookieHeader(value);
        return;
    }
    if (cookieViewPending_)
    {
        materializeCookies();
        parseCookieHeader(value);
        return;
    }
    cookieHeaderView_ = arena_.copyString(value);
    cookieViewPending_ = true;
}

void HttpRequestImpl::parseCookieHeader(std::string_view value) const
{
    LOG_TRACE << "cookies!!!:" << value;
    std::string_view remaining = value;
    while (!remaining.empty())
    {
        const auto semi = remaining.find(';');
        const auto pair = remaining.substr(0, semi);
        remaining = semi == std::string_view::npos
                        ? std::string_view{}
                        : remaining.substr(semi + 1);
        const auto equal = pair.find('=');
        if (equal == std::string_view::npos)
            continue;
        cookies_[std::string(utils::trim(pair.substr(0, equal)))] =
            std::string(utils::trim(pair.substr(equal + 1)));
    }
}

bool HttpRequestImpl::addHeaderViewLine(std::string_view line)
{
    auto [fieldView, valueView] = internal::parseHeaderLineSwar(
        line.data(), line.data() + line.size());
    if (valueView.data() == nullptr)
        return false;
    if (!isValidHeader(fieldView, valueView))
        return false;
    while (!valueView.empty() &&
           (valueView.front() == ' ' || valueView.front() == '\t'))
        valueView.remove_prefix(1);
    while (!valueView.empty() &&
           (valueView.back() == ' ' || valueView.back() == '\t'))
        valueView.remove_suffix(1);
    if (utils::ci_equals(fieldView, "cookie"))
    {
        storeCookieHeader(valueView);
        storeHeaderView(fieldView, valueView);
        return true;
    }
    const uint32_t fieldHash = headerNameHashLowered(fieldView);
    const bool isContentLength = utils::ci_equals(fieldView, "content-length");
    if (isContentLength)
    {
        size_t parsedLength = 0;
        if (!parseContentLength(valueView, parsedLength))
            return false;
        const bool duplicate = std::any_of(
            headerViews_.begin(),
            headerViews_.end(),
            [&](const HeaderView &view) {
                return view.hash == fieldHash &&
                       headerNameEqualsLowered(view.name, fieldView);
            });
        if (duplicate)
            return false;
        contentLengthHeaderValue_ = parsedLength;
    }
    else
    {
        const bool rejectDuplicate = utils::ci_equals(fieldView, "host") ||
                                     utils::ci_equals(fieldView,
                                                      "transfer-encoding") ||
                                     utils::ci_equals(fieldView, "expect");
        if (utils::ci_equals(fieldView, "transfer-encoding") &&
            valueView.empty())
            return false;
        if (utils::ci_equals(fieldView, "host") && valueView.empty() &&
            version_ == Version::kHttp11)
            return false;
        if (fieldView.size() == 6 && utils::ci_equals(fieldView, "expect"))
        {
            expectPtr_ = std::make_unique<std::string>(valueView);
        }
        else if (fieldView.size() == 10 &&
                 utils::ci_equals(fieldView, "connection"))
        {
            if (containsHttpToken(valueView, "close"))
            {
                keepAlive_ = false;
            }
            else if (version_ == Version::kHttp10 &&
                     containsHttpToken(valueView, "keep-alive"))
            {
                keepAlive_ = true;
            }
        }
        const bool duplicate = std::any_of(
            headerViews_.begin(),
            headerViews_.end(),
            [&](const HeaderView &view) {
                return view.hash == fieldHash &&
                       headerNameEqualsLowered(view.name, fieldView);
            });
        if (duplicate)
            return !rejectDuplicate;
    }
    storeHeaderView(fieldView, valueView);
    return true;
}

void HttpRequestImpl::storeHeaderView(std::string_view fieldView,
                                      std::string_view valueView)
{
    char *nameCopy = static_cast<char *>(
        arena_.allocate(fieldView.size() + 1, alignof(char)));
    uint32_t hash = 2166136261u;
    for (size_t i = 0; i < fieldView.size(); ++i)
    {
        const char lowered = internal::asciiToLowerChar(
            static_cast<unsigned char>(fieldView[i]));
        nameCopy[i] = lowered;
        hash ^= static_cast<unsigned char>(lowered);
        hash *= 16777619u;
    }
    nameCopy[fieldView.size()] = '\0';
    headerViews_.push_back(HeaderView{
        std::string_view(nameCopy, fieldView.size()),
        arena_.copyString(valueView),
        hash});
    headerViewIndexReady_ = false;
}

void HttpRequestImpl::setContentLengthHeaderView(size_t length)
{
    contentLengthHeaderValue_ = length;
    char numBuf[32];
    const auto numResult =
        std::to_chars(numBuf, numBuf + sizeof(numBuf), length);
    const std::string_view numView(numBuf,
                                   static_cast<size_t>(numResult.ptr - numBuf));
    if (headersMaterialized_)
    {
        headers_["content-length"] = std::string(numView);
        return;
    }
    for (auto &view : headerViews_)
    {
        if (headerNameEqualsLowered(view.name, "content-length"))
        {
            view.value = arena_.copyString(numView);
            return;
        }
    }
    storeHeaderView("content-length", numView);
}

void HttpRequestImpl::removeHeaderView(std::string_view lowerField)
{
    if (headersMaterialized_)
    {
        auto it = headers_.find(lowerField);
        if (it != headers_.end())
            headers_.erase(it);
        return;
    }
    for (size_t i = 0; i < headerViews_.size(); ++i)
    {
        if (headerNameEqualsLowered(headerViews_[i].name, lowerField))
        {
            headerViews_.erase(headerViews_.begin() +
                               static_cast<std::ptrdiff_t>(i));
            headerViewIndexReady_ = false;
            return;
        }
    }
}

void HttpRequestImpl::addHeaderView(std::string_view field,
                                    std::string_view value)
{
    if (!isValidHeader(field, value))
        return;
    if (headersMaterialized_)
    {
        std::string lowered(field);
        internal::lowercaseAsciiInPlace(lowered);
        headers_[std::move(lowered)] = std::string(value);
        return;
    }
    for (auto &view : headerViews_)
    {
        if (headerNameEqualsLowered(view.name, field))
        {
            view.value = arena_.copyString(value);
            return;
        }
    }
    storeHeaderView(field, value);
}

bool HttpRequestImpl::addHeader(std::string_view line)
{
    if (!headersMaterialized_)
        return addHeaderViewLine(line);
    auto [fieldView, valueView] = internal::parseHeaderLineSwar(
        line.data(), line.data() + line.size());
    if (valueView.data() == nullptr)
        return false;
    if (!isValidHeader(fieldView, valueView))
        return false;
    std::string field(fieldView);
    internal::lowercaseAsciiInPlace(field);
    while (!valueView.empty() &&
           (valueView.front() == ' ' || valueView.front() == '\t'))
        valueView.remove_prefix(1);
    while (!valueView.empty() &&
           (valueView.back() == ' ' || valueView.back() == '\t'))
        valueView.remove_suffix(1);
    std::string value(valueView);
    if (field.length() == 6 && field == "cookie")
    {
        storeCookieHeader(value);
        headers_.emplace(std::move(field), std::move(value));
    }
    else if (field == "content-length")
    {
        size_t parsedLength = 0;
        if (!parseContentLength(value, parsedLength))
            return false;
        auto inserted =
            headers_.emplace(std::move(field), std::move(value));
        if (!inserted.second)
            return false;
        contentLengthHeaderValue_ = parsedLength;
        return true;
    }
    else
    {
        const bool rejectDuplicate = field == "host" ||
                                     field == "transfer-encoding" ||
                                     field == "expect";
        if (field == "transfer-encoding" && value.empty())
            return false;
        if (field == "host" && value.empty() &&
            version_ == Version::kHttp11)
            return false;
        switch (field.length())
        {
            case 6:
                if (field == "expect")
                {
                    expectPtr_ = std::make_unique<std::string>(value);
                }
                break;
            case 10:
            {
                if (field == "connection")
                {
                    if (containsHttpToken(value, "close"))
                    {
                        keepAlive_ = false;
                    }
                    else if (version_ == Version::kHttp10 &&
                             containsHttpToken(value, "keep-alive"))
                    {
                        keepAlive_ = true;
                    }
                }
            }
            break;

            default:
                break;
        }
        auto inserted =
            headers_.emplace(std::move(field), std::move(value));
        if (!inserted.second && rejectDuplicate)
            return false;
    }
    return true;
}

HttpRequestPtr HttpRequest::newHttpRequest()
{
    auto req = std::make_shared<HttpRequestImpl>(nullptr);
    req->setMethod(drogon::Get);
    req->setVersion(drogon::Version::kHttp11);
    return req;
}

HttpRequestPtr HttpRequest::newHttpFormPostRequest()
{
    auto req = std::make_shared<HttpRequestImpl>(nullptr);
    req->setMethod(drogon::Post);
    req->setVersion(drogon::Version::kHttp11);
    req->contentType_ = CT_APPLICATION_X_FORM;
    req->flagForParsingContentType_ = true;
    return req;
}

HttpRequestPtr HttpRequest::newHttpJsonRequest(const JsonValue &data)
{
    JsonValueWriteOptions options;
    options.emitUTF8 = !app().isUnicodeEscapingUsedInJson();
    const auto &precision = app().getFloatPrecisionInJson();
    if (precision.first != 0)
    {
        options.precision = precision.first;
        options.precisionType =
            precision.second == "decimal"
                ? JsonValueWriteOptions::FloatPrecisionType::DecimalPlaces
                : JsonValueWriteOptions::FloatPrecisionType::SignificantDigits;
    }
    auto req = std::make_shared<HttpRequestImpl>(nullptr);
    req->setMethod(drogon::Get);
    req->setVersion(drogon::Version::kHttp11);
    req->contentType_ = CT_APPLICATION_JSON;
    req->setContent(data.toJsonString(options));
    req->flagForParsingContentType_ = true;
    return req;
}

HttpRequestPtr HttpRequest::newFileUploadRequest(
    const std::vector<UploadFile> &files)
{
    return std::make_shared<HttpFileUploadRequest>(files);
}

void HttpRequestImpl::swap(HttpRequestImpl &that) noexcept
{
    using std::swap;
    swap(method_, that.method_);
    swap(previousMethod_, that.previousMethod_);
    swap(version_, that.version_);
    swap(flagForParsingJson_, that.flagForParsingJson_);
    swap(flagForParsingParameters_, that.flagForParsingParameters_);
    swap(matchedPathPattern_, that.matchedPathPattern_);
    swap(path_, that.path_);
    swap(originalPath_, that.originalPath_);
    swap(pathEncode_, that.pathEncode_);
    swap(absoluteFormAuthority_, that.absoluteFormAuthority_);
    swap(query_, that.query_);
    swap(headers_, that.headers_);
    swap(headerViews_, that.headerViews_);
    swap(headersMaterialized_, that.headersMaterialized_);
    swap(cookies_, that.cookies_);
    swap(cookieHeaderView_, that.cookieHeaderView_);
    swap(cookieViewPending_, that.cookieViewPending_);
    swap(cookiesMaterialized_, that.cookiesMaterialized_);
    swap(contentLengthHeaderValue_, that.contentLengthHeaderValue_);
    swap(realContentLength_, that.realContentLength_);
    swap(parameters_, that.parameters_);
    arena_.swap(that.arena_);
    swap(iovHeaderBuffer_, that.iovHeaderBuffer_);
    iovRenderBuffer_.retrieveAll();
    that.iovRenderBuffer_.retrieveAll();
    swap(jsonPtr_, that.jsonPtr_);
    swap(sessionPtr_, that.sessionPtr_);
    swap(attributesPtr_, that.attributesPtr_);
    swap(cacheFilePtr_, that.cacheFilePtr_);
    swap(peer_, that.peer_);
    swap(local_, that.local_);
    swap(creationDate_, that.creationDate_);
    swap(content_, that.content_);
    swap(expectPtr_, that.expectPtr_);
    swap(contentType_, that.contentType_);
    swap(contentTypeString_, that.contentTypeString_);
    swap(keepAlive_, that.keepAlive_);
    swap(loop_, that.loop_);
    swap(flagForParsingContentType_, that.flagForParsingContentType_);
    swap(jsonParsingErrorPtr_, that.jsonParsingErrorPtr_);
    swap(routingParams_, that.routingParams_);
    swap(routingParamViews_, that.routingParamViews_);
    swap(routingViewsPending_, that.routingViewsPending_);
    swap(streamStatus_, that.streamStatus_);
    swap(streamReaderPtr_, that.streamReaderPtr_);
    swap(streamFinishCb_, that.streamFinishCb_);
    swap(streamExceptionPtr_, that.streamExceptionPtr_);
    swap(startProcessing_, that.startProcessing_);
    swap(connPtr_, that.connPtr_);
    swap(passThrough_, that.passThrough_);
    swap(isOnSecureConnection_, that.isOnSecureConnection_);
    swap(peerCertificate_, that.peerCertificate_);
    // The header index is derived from headerViews_; rebuild lazily.
    headerViewIndex_.clear();
    headerViewIndexReady_ = false;
    that.headerViewIndex_.clear();
    that.headerViewIndexReady_ = false;
}

const char *HttpRequestImpl::versionString() const
{
    const char *result = "UNKNOWN";
    switch (version_)
    {
        case Version::kHttp10:
            result = "HTTP/1.0";
            break;

        case Version::kHttp11:
            result = "HTTP/1.1";
            break;

        default:
            break;
    }
    return result;
}

const char *HttpRequestImpl::methodString() const
{
    const char *result = "UNKNOWN";
    switch (method_)
    {
        case Get:
            result = "GET";
            break;
        case Post:
            result = "POST";
            break;
        case Head:
            result = "HEAD";
            break;
        case Put:
            result = "PUT";
            break;
        case Delete:
            result = "DELETE";
            break;
        case Options:
            result = "OPTIONS";
            break;
        case Patch:
            result = "PATCH";
            break;
        case Propfind:
            result = "PROPFIND";
            break;
        case Mkcol:
            result = "MKCOL";
            break;
        case Copy:
            result = "COPY";
            break;
        case Move:
            result = "MOVE";
            break;
        default:
            break;
    }
    return result;
}

bool HttpRequestImpl::setMethod(const char *start, const char *end)
{
    assert(method_ == Invalid);
    std::string_view m(start, end - start);
    switch (m.length())
    {
        case 3:
            if (m == "GET")
            {
                method_ = Get;
            }
            else if (m == "PUT")
            {
                method_ = Put;
            }
            else
            {
                method_ = Invalid;
            }
            break;
        case 4:
            if (m == "POST")
            {
                method_ = Post;
            }
            else if (m == "HEAD")
            {
                method_ = Head;
            }
            else if (m == "COPY")
            {
                method_ = Copy;
            }
            else if (m == "MOVE")
            {
                method_ = Move;
            }
            else
            {
                method_ = Invalid;
            }
            break;
        case 5:
            if (m == "PATCH")
            {
                method_ = Patch;
            }
            else if (m == "MKCOL")
            {
                method_ = Mkcol;
            }
            else
            {
                method_ = Invalid;
            }
            break;
        case 6:
            if (m == "DELETE")
            {
                method_ = Delete;
            }
            else
            {
                method_ = Invalid;
            }
            break;
        case 7:
            if (m == "OPTIONS")
            {
                method_ = Options;
            }
            else
            {
                method_ = Invalid;
            }
            break;
        case 8:
            if (m == "PROPFIND")
            {
                method_ = Propfind;
            }
            else
            {
                method_ = Invalid;
            }
            break;
        default:
            method_ = Invalid;
            break;
    }
    return method_ != Invalid;
}

HttpRequestImpl::~HttpRequestImpl()
{
}

bool HttpRequestImpl::reserveBodySize(size_t length)
{
    assert(loop_->isInLoopThread());
    if (cacheFilePtr_)
    {
        return cacheFilePtr_->isValid();
    }
    if (length <= HttpAppFrameworkImpl::instance().getClientMaxMemoryBodySize())
    {
        content_.reserve(length);
        return true;
    }
    createTmpFile();
    if (!cacheFilePtr_ || !cacheFilePtr_->isValid())
    {
        return false;
    }
    if (!content_.empty())
    {
        if (!cacheFilePtr_->append(content_))
        {
            return false;
        }
        content_.clear();
    }
    return true;
}

bool HttpRequestImpl::appendToBody(const char *data, size_t length)
{
    assert(loop_->isInLoopThread());
    realContentLength_ += length;
    if (streamReaderPtr_)
    {
        assert(streamStatus_ == ReqStreamStatus::Open);
        // App code: an exception must not escape into the parser/event loop.
        try
        {
            streamReaderPtr_->onStreamData(data, length);
        }
        catch (...)
        {
            streamError(std::current_exception());
            return false;
        }
        return true;
    }
    else if (cacheFilePtr_)
    {
        return cacheFilePtr_->append(data, length);
    }
    else
    {
        if (content_.length() + length <=
            HttpAppFrameworkImpl::instance().getClientMaxMemoryBodySize())
        {
            content_.append(data, length);
            return true;
        }
        createTmpFile();
        if (!cacheFilePtr_ || !cacheFilePtr_->isValid())
        {
            return false;
        }
        if (!cacheFilePtr_->append(content_) ||
            !cacheFilePtr_->append(data, length))
        {
            return false;
        }
        content_.clear();
        return true;
    }
}

void HttpRequestImpl::createTmpFile()
{
    auto tmpfile = HttpAppFrameworkImpl::instance().getUploadPath();
    auto fileName = utils::getUuid(false);
    tmpfile.append("/tmp/")
        .append(1, fileName[0])
        .append(1, fileName[1])
        .append("/")
        .append(fileName);
    cacheFilePtr_ = std::make_unique<CacheFile>(tmpfile);
}

void HttpRequestImpl::setContentTypeString(const char *typeString,
                                           size_t typeStringLength)
{
    std::string sv(typeString, typeStringLength);
    if (!isValidHeader("content-type", sv))
    {
        LOG_ERROR << "Invalid characters in content-type, ignored";
        return;
    }
    auto contentType = parseContentType(sv);
    if (contentType == CT_NONE)
        contentType = CT_CUSTOM;
    contentType_ = contentType;
    contentTypeString_ = std::string(sv);
    flagForParsingContentType_ = true;
}

StreamDecompressStatus HttpRequestImpl::decompressBody()
{
    auto contentEncoding = findHeaderView("content-encoding");
    if (contentEncoding.empty() || contentEncoding == "identity")
    {
        if (!contentEncoding.empty())
            removeHeaderBy("content-encoding");
        return StreamDecompressStatus::Ok;
    }
#ifdef USE_BROTLI
    else if (contentEncoding == "br")
    {
        removeHeaderBy("content-encoding");
        auto status = decompressBodyBrotli();
        if (status == StreamDecompressStatus::Ok)
        {
            const auto length = bodyLength();
            addHeader("content-length", std::to_string(length));
            contentLengthHeaderValue_ = length;
        }
        return status;
    }
#endif
#ifdef USE_ZSTD
    else if (contentEncoding == "zstd")
    {
        removeHeaderBy("content-encoding");
        auto status = decompressBodyZstd();
        if (status == StreamDecompressStatus::Ok)
        {
            const auto length = bodyLength();
            addHeader("content-length", std::to_string(length));
            contentLengthHeaderValue_ = length;
        }
        return status;
    }
#endif
    else if (contentEncoding == "gzip")
    {
        removeHeaderBy("content-encoding");
        auto status = decompressBodyGzip();
        if (status == StreamDecompressStatus::Ok)
        {
            const auto length = bodyLength();
            addHeader("content-length", std::to_string(length));
            contentLengthHeaderValue_ = length;
        }
        return status;
    }
    return StreamDecompressStatus::NotSupported;
}

#ifdef USE_BROTLI
StreamDecompressStatus HttpRequestImpl::decompressBodyBrotli() noexcept
{
    auto minVal = [](size_t a, size_t b) { return a < b ? a : b; };
    std::unique_ptr<CacheFile> cacheFileHolder;
    std::string contentHolder;
    std::string_view compressed;
    if (cacheFilePtr_)
    {
        cacheFileHolder = std::move(cacheFilePtr_);
        compressed = cacheFileHolder->getStringView();
    }
    else
    {
        contentHolder = std::move(content_);
        compressed = contentHolder;
    }

    setBody("");
    const size_t maxBodySize =
        HttpAppFrameworkImpl::instance().getClientMaxBodySize();
    const size_t maxMemorySize =
        HttpAppFrameworkImpl::instance().getClientMaxMemoryBodySize();

    size_t availableIn = compressed.size();
    auto nextIn = (const uint8_t *)(compressed.data());
    auto decompressed = std::string(minVal(maxMemorySize, availableIn * 3), 0);
    size_t totalOut{0};
    auto s = BrotliDecoderCreateInstance(nullptr, nullptr, nullptr);
    size_t lastOut = 0;
    StreamDecompressStatus status = StreamDecompressStatus::Ok;
    while (true)
    {
        uint8_t *outPtr = (uint8_t *)decompressed.data();
        size_t availableOut = decompressed.size();
        auto result = BrotliDecoderDecompressStream(
            s, &availableIn, &nextIn, &availableOut, &outPtr, &totalOut);
        size_t outSize = totalOut - lastOut;
        lastOut = totalOut;

        if (totalOut > maxBodySize)
        {
            setBody("");
            status = StreamDecompressStatus::TooLarge;
            break;
        }

        if (result == BROTLI_DECODER_RESULT_SUCCESS)
        {
            if (!appendToBody(decompressed.data(), outSize))
            {
                setBody("");
                status = StreamDecompressStatus::DecompressError;
            }
            break;
        }
        else if (result == BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT)
        {
            if (!appendToBody(decompressed.data(), outSize))
            {
                setBody("");
                status = StreamDecompressStatus::DecompressError;
                break;
            }
            size_t currentSize = decompressed.size();
            decompressed.clear();
            decompressed.resize(minVal(currentSize * 2, maxMemorySize));
        }
        else
        {
            setBody("");
            status = StreamDecompressStatus::DecompressError;
            break;
        }
    }
    BrotliDecoderDestroyInstance(s);
    return status;
}
#endif

#ifdef USE_ZSTD
StreamDecompressStatus HttpRequestImpl::decompressBodyZstd() noexcept
{
    std::unique_ptr<CacheFile> cacheFileHolder;
    std::string contentHolder;
    std::string_view compressed;
    if (cacheFilePtr_)
    {
        cacheFileHolder = std::move(cacheFilePtr_);
        compressed = cacheFileHolder->getStringView();
    }
    else
    {
        contentHolder = std::move(content_);
        compressed = contentHolder;
    }

    setBody("");
    const size_t maxBodySize =
        HttpAppFrameworkImpl::instance().getClientMaxBodySize();

    auto stream = ZSTD_createDStream();
    if (!stream)
    {
        return StreamDecompressStatus::DecompressError;
    }
    ZSTD_DCtx_setParameter(stream, ZSTD_d_windowLogMax, 23);

    std::string decompressed(ZSTD_DStreamOutSize(), 0);
    ZSTD_inBuffer input = {compressed.data(), compressed.size(), 0};
    size_t totalOut{0};
    StreamDecompressStatus status = StreamDecompressStatus::Ok;
    while (true)
    {
        ZSTD_outBuffer output = {decompressed.data(), decompressed.size(), 0};
        const size_t result = ZSTD_decompressStream(stream, &output, &input);
        if (ZSTD_isError(result))
        {
            status = StreamDecompressStatus::DecompressError;
            break;
        }
        totalOut += output.pos;
        if (totalOut > maxBodySize)
        {
            status = StreamDecompressStatus::TooLarge;
            break;
        }
        if (!appendToBody(decompressed.data(), output.pos))
        {
            status = StreamDecompressStatus::DecompressError;
            break;
        }
        if (input.pos < input.size)
        {
            continue;
        }
        if (result == 0)
        {
            break;
        }
        if (output.pos < output.size)
        {
            status = StreamDecompressStatus::DecompressError;
            break;
        }
    }
    ZSTD_freeDStream(stream);
    if (status != StreamDecompressStatus::Ok)
    {
        setBody("");
    }
    return status;
}
#endif

StreamDecompressStatus HttpRequestImpl::decompressBodyGzip() noexcept
{
    auto minVal = [](size_t a, size_t b) { return a < b ? a : b; };
    std::unique_ptr<CacheFile> cacheFileHolder;
    std::string contentHolder;
    std::string_view compressed;
    if (cacheFilePtr_)
    {
        cacheFileHolder = std::move(cacheFilePtr_);
        compressed = cacheFileHolder->getStringView();
    }
    else
    {
        contentHolder = std::move(content_);
        compressed = contentHolder;
    }
    if (compressed.size() > (std::numeric_limits<uInt>::max)())
    {
        return StreamDecompressStatus::TooLarge;
    }

    z_stream strm = {nullptr,
                     0,
                     0,
                     nullptr,
                     0,
                     0,
                     nullptr,
                     nullptr,
                     nullptr,
                     nullptr,
                     nullptr,
                     0,
                     0,
                     0};
    strm.next_in = (Bytef *)compressed.data();
    strm.avail_in = static_cast<uInt>(compressed.size());
    strm.total_out = 0;
    strm.zalloc = Z_NULL;
    strm.zfree = Z_NULL;
    setBody("");
    const size_t maxBodySize =
        HttpAppFrameworkImpl::instance().getClientMaxBodySize();
    const size_t maxMemorySize =
        HttpAppFrameworkImpl::instance().getClientMaxMemoryBodySize();
    auto decompressed =
        std::string(minVal(compressed.size() * 2, maxMemorySize), 0);
    strm.next_out = (Bytef *)decompressed.data();
    strm.avail_out = static_cast<uInt>(decompressed.size());
    size_t lastOut = 0;
    if (inflateInit2(&strm, (15 + 32)) != Z_OK)
    {
        return StreamDecompressStatus::DecompressError;
    }

    StreamDecompressStatus status = StreamDecompressStatus::Ok;
    while (true)
    {
        int decompressStatus = inflate(&strm, Z_SYNC_FLUSH);

        if (strm.total_out > maxBodySize)
        {
            setBody("");
            status = StreamDecompressStatus::TooLarge;
            break;
        }

        size_t outSize = strm.total_out - lastOut;
        lastOut = strm.total_out;
        if (decompressStatus == Z_STREAM_END)
        {
            if (!appendToBody(decompressed.data(), outSize))
            {
                setBody("");
                status = StreamDecompressStatus::DecompressError;
            }
            break;
        }
        else if (decompressStatus != Z_OK)
        {
            setBody("");
            status = StreamDecompressStatus::DecompressError;
            break;
        }
        else
        {
            if (!appendToBody(decompressed.data(), outSize))
            {
                setBody("");
                status = StreamDecompressStatus::DecompressError;
                break;
            }
            size_t currentSize = decompressed.size();
            decompressed.clear();
            decompressed.resize(minVal(currentSize * 2, maxMemorySize));
            strm.next_out = (Bytef *)decompressed.data();
            strm.avail_out = static_cast<uInt>(decompressed.size());
        }
    }
    if (inflateEnd(&strm) != Z_OK)
    {
        setBody("");
        if (status == StreamDecompressStatus::Ok)
            status = StreamDecompressStatus::DecompressError;
        return status;
    }
    return status;
}

void HttpRequestImpl::setStreamReader(RequestStreamReaderPtr reader)
{
    assert(loop_->isInLoopThread());
    assert(!streamReaderPtr_);
    assert(streamStatus_ > ReqStreamStatus::None);

    if (streamExceptionPtr_)
    {
        assert(streamStatus_ == ReqStreamStatus::Error);
        reader->onStreamFinish(std::move(streamExceptionPtr_));
        streamExceptionPtr_ = nullptr;
        return;
    }
    if (cacheFilePtr_)
    {
        auto bodyPieceView = cacheFilePtr_->getStringView();
        if (cacheFilePtr_->hasReadError())
        {
            cacheFilePtr_.reset();
            reader->onStreamFinish(std::make_exception_ptr(std::runtime_error(
                "failed to read request body spill file")));
            return;
        }
        if (!bodyPieceView.empty())
            reader->onStreamData(bodyPieceView.data(), bodyPieceView.length());
        cacheFilePtr_.reset();
    }
    else if (!content_.empty())
    {
        reader->onStreamData(content_.data(), content_.length());
        content_.clear();
    }
    if (streamStatus_ == ReqStreamStatus::Finish)
    {
        reader->onStreamFinish({});
    }
    else
    {
        streamReaderPtr_ = std::move(reader);
    }
}

void HttpRequestImpl::streamStart()
{
    assert(streamStatus_ == ReqStreamStatus::None);
    streamStatus_ = ReqStreamStatus::Open;
}

void HttpRequestImpl::streamFinish()
{
    assert(loop_->isInLoopThread());
    if (streamStatus_ != ReqStreamStatus::Open)
        return;  // already terminal; ignore duplicate completion
    streamStatus_ = ReqStreamStatus::Finish;
    if (streamFinishCb_)
    {
        auto cb = std::move(streamFinishCb_);
        streamFinishCb_ = nullptr;
        try
        {
            cb();
        }
        catch (...)
        {
            LOG_ERROR << "Exception in request stream finish callback";
        }
    }
    if (streamReaderPtr_)
    {
        auto reader = std::move(streamReaderPtr_);
        streamReaderPtr_ = nullptr;
        try
        {
            reader->onStreamFinish({});
        }
        catch (...)
        {
            LOG_ERROR << "Exception in request stream reader onStreamFinish";
        }
    }
}

void HttpRequestImpl::streamError(std::exception_ptr ex)
{
    assert(loop_->isInLoopThread());
    if (streamStatus_ != ReqStreamStatus::Open)
        return;  // already terminal; ignore duplicate error
    streamStatus_ = ReqStreamStatus::Error;
    if (streamReaderPtr_)
    {
        auto reader = std::move(streamReaderPtr_);
        streamReaderPtr_ = nullptr;
        try
        {
            reader->onStreamFinish(std::move(ex));
        }
        catch (...)
        {
            LOG_ERROR << "Exception in request stream reader onStreamFinish";
        }
    }
    else
    {
        streamExceptionPtr_ = std::move(ex);
    }

    if (streamFinishCb_)
    {
        auto cb = std::move(streamFinishCb_);
        streamFinishCb_ = nullptr;
        try
        {
            cb();
        }
        catch (...)
        {
            LOG_ERROR << "Exception in request stream finish callback";
        }
    }
}

void HttpRequestImpl::waitForStreamFinish(std::function<void()> &&cb)
{
    assert(loop_->isInLoopThread());
    assert(streamStatus_ > ReqStreamStatus::None);

    if (streamStatus_ <= ReqStreamStatus::Open)
    {
        assert(!streamFinishCb_);
        streamFinishCb_ = std::move(cb);
    }
    else
    {
        cb();
    }
}

void HttpRequestImpl::quitStreamMode()
{
    assert(loop_->isInLoopThread());
    assert(streamStatus_ >= ReqStreamStatus::Finish);
    assert(!streamReaderPtr_);
    streamStatus_ = ReqStreamStatus::None;
}
