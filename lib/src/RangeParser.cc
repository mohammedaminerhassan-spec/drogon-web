#include "RangeParser.h"

#include <limits>

using namespace drogon;

static constexpr size_t MAX_SIZE = (std::numeric_limits<size_t>::max)();
static constexpr size_t MAX_TEN = MAX_SIZE / 10;
static constexpr size_t MAX_DIGIT = MAX_SIZE % 10;
#define DR_SKIP_WHITESPACE(p, e) \
    while ((p) < (e) && *(p) == ' ') { ++(p); }
#define DR_ISDIGIT(p, e) ((p) < (e) && '0' <= *(p) && *(p) <= '9')
#define DR_WOULD_OVERFLOW(base, digit) \
    (static_cast<size_t>(base) > MAX_TEN || \
    (static_cast<size_t>(base) >= MAX_TEN && \
    static_cast<size_t>(digit) - '0' > MAX_DIGIT))
FileRangeParseResult drogon::parseRangeHeader(std::string_view rangeStr,
                                              size_t contentLength,
                                              std::vector<FileRange> &ranges)
{
    if (rangeStr.size() < 7 || rangeStr.substr(0, 6) != "bytes=")
    {
        return InvalidRange;
    }
    const char *iter = rangeStr.data() + 6;
    const char *const iterEnd = rangeStr.data() + rangeStr.size();

    size_t totalSize = 0;
    while (true)
    {
        size_t start = 0;
        size_t end = 0;
        bool isSuffix = false;

        DR_SKIP_WHITESPACE(iter, iterEnd);

        if (iter < iterEnd && *iter == '-')
        {
            isSuffix = true;
            ++iter;
        }
        else
        {
            if (!DR_ISDIGIT(iter, iterEnd))
            {
                return InvalidRange;
            }
            while (DR_ISDIGIT(iter, iterEnd))
            {
                if (DR_WOULD_OVERFLOW(start, *iter))
                {
                    return NotSatisfiable;
                }
                start = start * 10 + (*iter++ - '0');
            }
            DR_SKIP_WHITESPACE(iter, iterEnd);
            if (iter >= iterEnd || *iter++ != '-')
            {
                return InvalidRange;
            }
            DR_SKIP_WHITESPACE(iter, iterEnd);
            if (iter >= iterEnd || *iter == ',')
            {
                end = contentLength;
                if (start < end)
                {
                    if (totalSize > MAX_SIZE - (end - start))
                    {
                        return NotSatisfiable;
                    }
                    totalSize += end - start;
                    ranges.push_back({start, end});
                    if (ranges.size() > 100)
                    {
                        return InvalidRange;
                    }
                }
                if (iter >= iterEnd || *iter++ != ',')
                {
                    break;
                }
                continue;
            }
        }
        if (!DR_ISDIGIT(iter, iterEnd))
        {
            return InvalidRange;
        }
        while (DR_ISDIGIT(iter, iterEnd))
        {
            if (DR_WOULD_OVERFLOW(end, *iter))
            {
                return NotSatisfiable;
            }
            end = end * 10 + (*iter++ - '0');
        }
        DR_SKIP_WHITESPACE(iter, iterEnd);

        if (iter < iterEnd && *iter != ',')
        {
            return InvalidRange;
        }
        if (isSuffix)
        {
            start = (end < contentLength) ? contentLength - end : 0;
            end = contentLength - 1;
        }
        if (end >= contentLength)
        {
            end = contentLength;
        }
        else
        {
            ++end;
        }
        if (start < end)
        {
            ranges.push_back({start, end});
            if (totalSize > MAX_SIZE - (end - start))
            {
                return NotSatisfiable;
            }
            totalSize += end - start;
            if (ranges.size() > 100)
            {
                return InvalidRange;
            }
        }
        if (iter >= iterEnd || *iter++ != ',')
        {
            break;
        }
    }

    if (ranges.size() == 0 || totalSize > contentLength)
    {
        return NotSatisfiable;
    }
    return ranges.size() == 1 ? SinglePart : MultiPart;
}

#undef DR_SKIP_WHITESPACE
#undef DR_ISDIGIT
#undef DR_WOULD_OVERFLOW
