#include <drogon/nosql/RedisResult.h>
#include <drogon/nosql/RedisClient.h>
#include <hiredis/hiredis.h>
#include <stdexcept>

using namespace drogon::nosql;

std::string RedisResult::getStringForDisplaying() const noexcept
{
    return getStringForDisplayingWithIndent(0);
}

std::string RedisResult::getStringForDisplayingWithIndent(
    size_t indent) const noexcept
{
    switch (result_->type)
    {
        case REDIS_REPLY_STRING:
            return "\"" + std::string{result_->str, result_->len} + "\"";
        case REDIS_REPLY_STATUS:
            return std::string{result_->str, result_->len};
        case REDIS_REPLY_ERROR:
            return "'ERROR:" + std::string{result_->str, result_->len} + "'";
        case REDIS_REPLY_NIL:
            return "(nil)";
        case REDIS_REPLY_INTEGER:
            return std::to_string(result_->integer);
        case REDIS_REPLY_ARRAY:
#if defined(REDIS_REPLY_MAP)
        case REDIS_REPLY_MAP:
#endif
#if defined(REDIS_REPLY_SET)
        case REDIS_REPLY_SET:
#endif
#if defined(REDIS_REPLY_PUSH)
        case REDIS_REPLY_PUSH:
#endif
        {
            std::string ret;
            for (size_t i = 0; i < result_->elements; ++i)
            {
                std::string lineNum = std::to_string(i + 1) + ") ";
                if (i > 0)
                {
                    ret += std::string(indent, ' ');
                }
                ret += lineNum;
                ret += RedisResult(result_->element[i])
                           .getStringForDisplayingWithIndent(lineNum.length());
                if (i != result_->elements - 1)
                {
                    ret += '\n';
                }
            }
            return ret;
        }
        default:
            return "*";
    }
}

std::string_view RedisResult::asStringView() const noexcept(false)
{
    auto rtype = type();
    if (rtype == RedisResultType::kString ||
        rtype == RedisResultType::kStatus || rtype == RedisResultType::kError)
    {
        return std::string_view{result_->str,
                                static_cast<size_t>(result_->len)};
    }
    throw RedisException(RedisErrorCode::kBadType, "bad type");
}

std::string RedisResult::asString() const noexcept(false)
{
    auto rtype = type();
    if (rtype == RedisResultType::kString ||
        rtype == RedisResultType::kStatus || rtype == RedisResultType::kError)
    {
        return std::string(result_->str, result_->len);
    }
    else if (rtype == RedisResultType::kInteger)
    {
        return std::to_string(result_->integer);
    }
    else
    {
        throw RedisException(RedisErrorCode::kBadType, "bad type");
    }
}

RedisResultType RedisResult::type() const noexcept
{
    switch (result_->type)
    {
        case REDIS_REPLY_STRING:
            return RedisResultType::kString;
        case REDIS_REPLY_ARRAY:
            return RedisResultType::kArray;
        case REDIS_REPLY_INTEGER:
            return RedisResultType::kInteger;
        case REDIS_REPLY_NIL:
            return RedisResultType::kNil;
        case REDIS_REPLY_STATUS:
            return RedisResultType::kStatus;
#if defined(REDIS_REPLY_BOOL)
        case REDIS_REPLY_BOOL:
            return RedisResultType::kInteger;
#endif
#if defined(REDIS_REPLY_DOUBLE)
        case REDIS_REPLY_DOUBLE:
            return RedisResultType::kString;
#endif
#if defined(REDIS_REPLY_BIG_NUMBER)
        case REDIS_REPLY_BIG_NUMBER:
            return RedisResultType::kString;
#endif
#if defined(REDIS_REPLY_VERBATIM_STRING)
        case REDIS_REPLY_VERBATIM_STRING:
            return RedisResultType::kString;
#endif
#if defined(REDIS_REPLY_MAP)
        case REDIS_REPLY_MAP:
            return RedisResultType::kArray;
#endif
#if defined(REDIS_REPLY_SET)
        case REDIS_REPLY_SET:
            return RedisResultType::kArray;
#endif
#if defined(REDIS_REPLY_PUSH)
        case REDIS_REPLY_PUSH:
            return RedisResultType::kArray;
#endif
        case REDIS_REPLY_ERROR:
        default:
            return RedisResultType::kError;
    }
}

std::vector<RedisResult> RedisResult::asArray() const noexcept(false)
{
    auto rtype = type();
    if (rtype == RedisResultType::kArray)
    {
        std::vector<RedisResult> array;
        array.reserve(result_->elements);
        for (size_t i = 0; i < result_->elements; ++i)
        {
            array.emplace_back(result_->element[i]);
        }
        return array;
    }
    throw RedisException(RedisErrorCode::kBadType, "bad type");
}

size_t RedisResult::arraySize() const noexcept(false)
{
    if (type() == RedisResultType::kArray)
    {
        return static_cast<size_t>(result_->elements);
    }
    throw RedisException(RedisErrorCode::kBadType, "bad type");
}

RedisResult RedisResult::arrayElement(size_t index) const noexcept(false)
{
    if (type() != RedisResultType::kArray)
    {
        throw RedisException(RedisErrorCode::kBadType, "bad type");
    }
    if (index >= static_cast<size_t>(result_->elements))
    {
        throw std::out_of_range("RedisResult array index out of range");
    }
    return RedisResult(result_->element[index]);
}

long long RedisResult::asInteger() const noexcept(false)
{
    if (type() == RedisResultType::kInteger)
        return result_->integer;
    throw RedisException(RedisErrorCode::kBadType, "bad type");
}

bool RedisResult::isNil() const noexcept
{
    return type() == RedisResultType::kNil;
}
