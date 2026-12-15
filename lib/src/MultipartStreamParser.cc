#include "MultipartStreamParser.h"
#include "HttpUtils.h"
#include <cassert>
#include <cstring>

using namespace drogon;
using drogon::internal::parseHeaderParameter;
using drogon::internal::parseLine;
using drogon::internal::parseMultipartBoundary;
using drogon::internal::startsWith;
using drogon::internal::startsWithIgnoreCase;

namespace
{
bool hasNulOrControl(std::string_view value)
{
    for (const unsigned char c : value)
    {
        if (c < 0x20 || c == 0x7f)
        {
            return true;
        }
    }
    return false;
}
}

MultipartStreamParser::MultipartStreamParser(const std::string &contentType)
{
    std::string_view boundary;
    if (!parseMultipartBoundary(contentType, boundary))
    {
        isValid_ = false;
        return;
    }
    boundary_ = boundary;
    dashBoundaryCrlf_ = dash_ + boundary_ + crlf_;
    crlfDashBoundary_ = crlf_ + dash_ + boundary_;
}

void drogon::MultipartStreamParser::parse(
    const char *data,
    size_t length,
    const drogon::RequestStreamReader::MultipartHeaderCallback &headerCb,
    const drogon::RequestStreamReader::StreamDataCallback &dataCb)
{
    if (!isValid_ || isFinished_)
    {
        return;
    }
    if (!headerCb || !dataCb)
    {
        isValid_ = false;
        return;
    }
    if (data == nullptr && length > 0)
    {
        isValid_ = false;
        return;
    }
    buffer_.append(data, length);

    while (buffer_.size() > 0)
    {
        switch (status_)
        {
            case Status::kExpectFirstBoundary:
            {
                if (buffer_.size() < dashBoundaryCrlf_.size())
                {
                    return;
                }
                std::string_view v = buffer_.view();
                auto pos = v.find(dashBoundaryCrlf_);
                if (pos == std::string::npos)
                {
                    buffer_.eraseFront(buffer_.size() -
                                       dashBoundaryCrlf_.size());
                    return;
                }
                buffer_.eraseFront(pos + dashBoundaryCrlf_.size());
                status_ = Status::kExpectNewEntry;
                continue;
            }
            case Status::kExpectNewEntry:
            {
                if (++partCount_ > maxParts_)
                {
                    isValid_ = false;
                    return;
                }
                headerLines_ = 0;
                headerBytes_ = 0;
                currentHeader_.name.clear();
                currentHeader_.filename.clear();
                currentHeader_.contentType.clear();
                status_ = Status::kExpectHeader;
                continue;
            }
            case Status::kExpectHeader:
            {
                std::string_view v = buffer_.view();
                auto pos = v.find(crlf_);
                if (pos == std::string::npos)
                {
                    if (buffer_.size() > 60 * 1024 ||
                        headerBytes_ + buffer_.size() > maxTotalHeaderSize_)
                    {
                        isValid_ = false;
                    }
                    return;
                }
                if (pos > 60 * 1024 ||
                    headerBytes_ + pos + crlf_.size() > maxTotalHeaderSize_)
                {
                    isValid_ = false;
                    return;
                }
                headerBytes_ += pos + crlf_.size();
                if (pos == 0)
                {
                    buffer_.eraseFront(crlf_.size());
                    status_ = Status::kExpectBody;
                    headerCb(currentHeader_);
                    continue;
                }
                if (++headerLines_ > maxHeaderLines_)
                {
                    isValid_ = false;
                    return;
                }
                auto [keyView, valueView] = parseLine(v.data(), v.data() + pos);
                if (keyView.empty() || valueView.empty())
                {
                    isValid_ = false;
                    return;
                }

                if (startsWithIgnoreCase(keyView, "content-type"))
                {
                    currentHeader_.contentType = valueView;
                }
                else if (startsWithIgnoreCase(keyView, "content-disposition"))
                {
                    std::string_view name;
                    if (!parseHeaderParameter(valueView, "name", name))
                    {
                        isValid_ = false;
                        return;
                    }
                    currentHeader_.name = name;
                    std::string_view fileName;
                    if (parseHeaderParameter(valueView, "filename", fileName))
                    {
                        if (hasNulOrControl(fileName))
                        {
                            isValid_ = false;
                            return;
                        }
                        currentHeader_.filename = fileName;
                    }
                }
                buffer_.eraseFront(pos + crlf_.size());
                continue;
            }
            case Status::kExpectBody:
            {
                while (true)
                {
                    std::string_view v = buffer_.view();
                    auto pos = v.find(crlfDashBoundary_);
                    if (pos == std::string_view::npos)
                    {
                        const size_t keep = crlfDashBoundary_.size() + 1;
                        if (v.size() > keep)
                        {
                            const size_t len = v.size() - keep;
                            dataCb(v.data(), len);
                            buffer_.eraseFront(len);
                        }
                        return;
                    }
                    const auto suffix =
                        v.substr(pos + crlfDashBoundary_.size());
                    if (suffix.size() < 2)
                    {
                        if (pos > 0)
                        {
                            dataCb(v.data(), pos);
                            buffer_.eraseFront(pos);
                        }
                        return;
                    }
                    if (!startsWith(suffix, crlf_) &&
                        !startsWith(suffix, dash_))
                    {
                        dataCb(v.data(), pos + 1);
                        buffer_.eraseFront(pos + 1);
                        continue;
                    }
                    dataCb(v.data(), pos);
                    if (pos > 0)
                    {
                        dataCb(v.data() + pos, 0);
                    }
                    buffer_.eraseFront(pos + crlfDashBoundary_.size());
                    status_ = Status::kExpectEndOrNewEntry;
                    break;
                }
                continue;
            }
            case Status::kExpectEndOrNewEntry:
            {
                std::string_view v = buffer_.view();
                if (v.size() < crlf_.size())
                {
                    return;
                }
                if (startsWith(v, crlf_))
                {
                    buffer_.eraseFront(crlf_.size());
                    status_ = Status::kExpectNewEntry;
                    continue;
                }
                if (v.size() < dash_.size())
                {
                    return;
                }
                if (startsWith(v, dash_))
                {
                    isFinished_ = true;
                    buffer_.clear();
                    return;
                }
                isValid_ = false;
                return;
            }
        }
    }
}

std::string_view MultipartStreamParser::Buffer::view() const
{
    return {buffer_.data() + bufHead_, size()};
}

void MultipartStreamParser::Buffer::append(const char *data, size_t length)
{
    // Invariant maintained here: when capacity() > 0 the string size
    // equals capacity(), so writes through data() stay in bounds.
    // clear() is the only place that shrinks size below capacity.
    if (buffer_.size() < buffer_.capacity())
        buffer_.resize(buffer_.capacity());
    const size_t remainSize = size();
    if (bufTail_ + length > buffer_.capacity())
    {
        if (remainSize + length <= buffer_.capacity())
        {
            // Tail room exhausted but the live range fits: compact
            // in place. Compaction happens only here (when the
            // head has advanced far enough that the tail hit the
            // end), not on every append.
            if (remainSize > 0 && bufHead_ > 0)
                std::memmove(buffer_.data(),
                             buffer_.data() + bufHead_,
                             remainSize);
        }
        else
        {
            // Doubling growth instead of exact-fit resize per
            // append (which realloc-copied the live range on
            // every incrementally growing line).
            size_t newCapacity = buffer_.capacity() != 0
                                     ? buffer_.capacity() * 2
                                     : remainSize + length;
            if (newCapacity < remainSize + length)
                newCapacity = remainSize + length;
            buffer_.reserve(newCapacity);
            if (remainSize > 0 && bufHead_ > 0)
                std::memmove(buffer_.data(),
                             buffer_.data() + bufHead_,
                             remainSize);
            buffer_.resize(buffer_.capacity());
        }
        bufHead_ = 0;
        bufTail_ = remainSize;
    }
    if (length > 0)
        std::memcpy(buffer_.data() + bufTail_, data, length);
    bufTail_ += length;
}

size_t MultipartStreamParser::Buffer::size() const
{
    return bufTail_ - bufHead_;
}

void MultipartStreamParser::Buffer::eraseFront(size_t length)
{
    assert(length <= size());
    bufHead_ += length;
}

void MultipartStreamParser::Buffer::clear()
{
    buffer_.clear();
    bufHead_ = 0;
    bufTail_ = 0;
}
