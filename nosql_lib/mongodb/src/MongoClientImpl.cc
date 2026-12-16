#include "MongoClientImpl.h"
#include "../../BoundedExecutor.h"

#include <bson/bson.h>
#include <mongoc/mongoc.h>
#include <ultrantor/utils/Logger.h>
#include <drogon/utils/Utilities.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <thread>
#include <utility>
#include <vector>

namespace drogon
{
namespace nosql
{
namespace
{
void ensureMongocInit()
{
    static std::once_flag once;
    std::call_once(once, []() { mongoc_init(); });
}
constexpr size_t kMaxBsonJsonBytes = 16 * 1024 * 1024;
constexpr size_t kMaxJsonDepth = 200;
constexpr size_t kMaxJsonNodes = 1000000;
// Pool-pop wait bound. This wait runs ON a shared BoundedExecutor worker:
// keeping it at 5s let a handful of MongoDB operations against an
// exhausted pool stall every other NoSQL client (they share the
// process-wide worker pool) into kOverloaded. 2s still covers transient
// pool exhaustion; the per-client in-flight cap in launch() bounds how
// many workers a single client can occupy at once.
constexpr int32_t kPoolPopTimeoutMs = 2000;
// Accumulated-size cap for doFind(): a find with maxDocs==0 used to
// accumulate the ENTIRE result set into a std::vector<JsonValue> with no
// byte bound (only the 100000-document kHardMaxDocs count bound applied),
// so one large collection could retain hundreds of MiB on a worker. The
// estimate is the same node/string estimator used for executor byte
// admission; exceeding the cap fails the operation with kTooLarge instead
// of growing without bound. Callers that need more should pass an explicit
// maxDocs and paginate with skip.
constexpr size_t kMaxFindResultBytes = 64 * 1024 * 1024;
// Internal soft in-flight cap applied when the user did not call
// setMaxInFlight(): bounds how many shared-executor workers ONE MongoDB
// client can occupy with pool-pop/operation waits, so a slow or down
// MongoDB server cannot starve the other NoSQL clients sharing the
// process-wide pool. Clamped to [2, 16]; setMaxInFlight() overrides.
size_t internalDefaultInFlightCap()
{
    const size_t workers = sharedBoundedExecutor().workerCount();
    size_t cap = workers / 2;
    if (cap < 2)
    {
        cap = 2;
    }
    if (cap > 16)
    {
        cap = 16;
    }
    return cap;
}
void invokeCallbackSafely(const std::function<void()> &fn, const char *what)
{
    try
    {
        fn();
    }
    catch (const std::exception &e)
    {
        LOG_ERROR << "mongo " << what << " callback threw: " << e.what();
    }
    catch (...)
    {
        LOG_ERROR << "mongo " << what << " callback threw unknown exception";
    }
}
std::string redactUriUserinfo(const char *message)
{
    if (!message)
    {
        return "unknown error";
    }
    std::string text(message);
    auto scheme = text.find("://");
    if (scheme != std::string::npos)
    {
        auto authorityStart = scheme + 3;
        auto at = text.find('@', authorityStart);
        auto slash = text.find('/', authorityStart);
        if (at != std::string::npos &&
            (slash == std::string::npos || at < slash))
        {
            text.replace(authorityStart, at - authorityStart, "***");
        }
    }
    return text;
}

struct BsonDestroy
{
    void operator()(bson_t *p) const noexcept
    {
        if (p)
        {
            bson_destroy(p);
        }
    }
};
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wignored-attributes"
#endif
using BsonPtr = std::unique_ptr<bson_t, BsonDestroy>;
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

struct CollectionDestroy
{
    void operator()(mongoc_collection_t *p) const noexcept
    {
        if (p)
        {
            mongoc_collection_destroy(p);
        }
    }
};
using CollectionPtr = std::unique_ptr<mongoc_collection_t, CollectionDestroy>;

struct CursorDestroy
{
    void operator()(mongoc_cursor_t *p) const noexcept
    {
        if (p)
        {
            mongoc_cursor_destroy(p);
        }
    }
};
using CursorPtr = std::unique_ptr<mongoc_cursor_t, CursorDestroy>;

struct BsonFree
{
    void operator()(char *p) const noexcept
    {
        if (p)
        {
            bson_free(p);
        }
    }
};
using BsonStringPtr = std::unique_ptr<char, BsonFree>;
struct StackBson
{
    bson_t doc;
    StackBson()
    {
        bson_init(&doc);
    }
    ~StackBson()
    {
        bson_destroy(&doc);
    }
    StackBson(const StackBson &) = delete;
    StackBson &operator=(const StackBson &) = delete;
    bson_t *get()
    {
        return &doc;
    }
    const bson_t *get() const
    {
        return &doc;
    }
};

MongoException makeException(const bson_error_t &error, const char *context)
{
    std::string message(context);
    message += " failed: ";
    message += error.message ? error.message : "unknown error";
    message += " (domain=" + std::to_string(error.domain);
    message += ", code=" + std::to_string(error.code) + ")";
    return MongoException(MongoErrorCode::kServerError, std::move(message));
}

std::string stringifyJson(const JsonValue &value)
{
    JsonValueWriteOptions options;
    options.emitUTF8 = true;
    return value.toJsonString(options);
}
void validateJsonLimits(const JsonValue &value,
                        size_t depth,
                        size_t &nodes,
                        const char *what)
{
    if (depth > kMaxJsonDepth || ++nodes > kMaxJsonNodes)
    {
        throw MongoException(
            MongoErrorCode::kConversionError,
            std::string(what) + " exceeds maximum JSON depth/node count");
    }
    if (value.isObject() || value.isArray())
    {
        for (auto it = value.begin(); it != value.end(); ++it)
        {
            validateJsonLimits(*it, depth + 1, nodes, what);
        }
    }
}
size_t estimateJsonPayloadBytes(const JsonValue &value)
{
    constexpr size_t kSaturation = 256 * 1024 * 1024;
    size_t total = 0;
    std::vector<const JsonValue *> stack;
    stack.push_back(&value);
    while (!stack.empty())
    {
        const JsonValue *node = stack.back();
        stack.pop_back();
        total += 64;
        if (total >= kSaturation)
        {
            return total;
        }
        if (node->isString())
        {
            total += node->asStringView().size();
        }
        else if (node->isObject())
        {
            for (const auto &member : node->members())
            {
                total += member.first.size();
                stack.push_back(&member.second);
            }
        }
        else if (node->isArray())
        {
            for (const auto &element : node->elements())
            {
                stack.push_back(&element);
            }
        }
        if (total >= kSaturation)
        {
            return total;
        }
    }
    return total;
}
size_t estimateJsonPayloadBytes(const std::vector<JsonValue> &values)
{
    size_t total = 0;
    for (const auto &value : values)
    {
        total += estimateJsonPayloadBytes(value);
        if (total >= 256 * 1024 * 1024)
        {
            break;
        }
    }
    return total;
}
[[noreturn]] void throwUnrepresentable(const char *what, const char *detail)
{
    throw MongoException(MongoErrorCode::kConversionError,
                         std::string("value in ") + what +
                             " cannot be represented in BSON: " + detail);
}

void requireAppendOk(bool ok, const char *what, const char *key)
{
    if (!ok)
    {
        throwUnrepresentable(what, key);
    }
}

bool parseInt64Strict(std::string_view text, int64_t &out)
{
    try
    {
        out = drogon::utils::fromString<int64_t>(std::string(text));
        return true;
    }
    catch (...)
    {
        return false;
    }
}

int64_t daysFromCivil(int64_t year, unsigned month, unsigned day)
{
    year -= month <= 2;
    const int64_t era = (year >= 0 ? year : year - 399) / 400;
    const unsigned yearOfEra = static_cast<unsigned>(year - era * 400);
    const unsigned dayOfYear =
        (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    const unsigned dayOfEra =
        yearOfEra * 365 + yearOfEra / 4 - yearOfEra / 100 + dayOfYear;
    return era * 146097 + static_cast<int64_t>(dayOfEra) - 719468;
}

bool parseIso8601ToMs(std::string_view text, int64_t &outMs)
{
    auto digits = [](std::string_view s, size_t pos, size_t count,
                     int64_t &out) {
        if (pos + count > s.size())
        {
            return false;
        }
        int64_t value = 0;
        for (size_t i = 0; i < count; ++i)
        {
            const char c = s[pos + i];
            if (c < '0' || c > '9')
            {
                return false;
            }
            value = value * 10 + (c - '0');
        }
        out = value;
        return true;
    };
    int64_t year = 0;
    int64_t month = 0;
    int64_t day = 0;
    if (text.size() < 10 || !digits(text, 0, 4, year) || text[4] != '-' ||
        !digits(text, 5, 2, month) || text[7] != '-' ||
        !digits(text, 8, 2, day) || month < 1 || month > 12 || day < 1 ||
        day > 31)
    {
        return false;
    }
    int64_t hour = 0;
    int64_t minute = 0;
    int64_t second = 0;
    int64_t millis = 0;
    int64_t offsetMinutes = 0;
    size_t pos = 10;
    if (pos < text.size())
    {
        if (text[pos] != 'T' && text[pos] != 't')
        {
            return false;
        }
        ++pos;
        if (!digits(text, pos, 2, hour) || pos + 2 >= text.size() ||
            text[pos + 2] != ':' || !digits(text, pos + 3, 2, minute) ||
            pos + 5 >= text.size() || text[pos + 5] != ':' ||
            !digits(text, pos + 6, 2, second) || hour > 23 || minute > 59 ||
            second > 60)
        {
            return false;
        }
        pos += 8;
        if (pos < text.size() && text[pos] == '.')
        {
            ++pos;
            int64_t scale = 100;
            size_t fractionDigits = 0;
            while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9')
            {
                if (scale > 0)
                {
                    millis += (text[pos] - '0') * scale;
                    scale /= 10;
                }
                ++pos;
                ++fractionDigits;
            }
            if (fractionDigits == 0)
            {
                return false;
            }
        }
        if (pos < text.size() && (text[pos] == 'Z' || text[pos] == 'z'))
        {
            ++pos;
        }
        else if (pos < text.size() &&
                 (text[pos] == '+' || text[pos] == '-'))
        {
            const bool negative = text[pos] == '-';
            ++pos;
            int64_t offsetHour = 0;
            int64_t offsetMinute = 0;
            if (!digits(text, pos, 2, offsetHour))
            {
                return false;
            }
            pos += 2;
            if (pos < text.size() && text[pos] == ':')
            {
                ++pos;
            }
            if (!digits(text, pos, 2, offsetMinute) || offsetHour > 23 ||
                offsetMinute > 59)
            {
                return false;
            }
            pos += 2;
            offsetMinutes = offsetHour * 60 + offsetMinute;
            if (negative)
            {
                offsetMinutes = -offsetMinutes;
            }
        }
        else if (pos != text.size())
        {
            return false;
        }
    }
    if (pos != text.size())
    {
        return false;
    }
    const int64_t days = daysFromCivil(year,
                                       static_cast<unsigned>(month),
                                       static_cast<unsigned>(day));
    outMs = (((days * 24 + hour) * 60 + minute) * 60 + second) * 1000 +
            millis - offsetMinutes * 60000;
    return true;
}

bool appendExtendedWrapper(bson_t *doc,
                           const char *key,
                           int keyLength,
                           const JsonValue &value,
                           const char *what)
{
    const auto &members = value.members();
    auto malformed = [&what](const char *wrapper) {
        throwUnrepresentable(what, wrapper);
    };
    if (members.size() == 1)
    {
        const auto it = members.begin();
        const std::string &name = it->first;
        const JsonValue &inner = it->second;
        if (name == "$oid")
        {
            const std::string_view hex = inner.asStringView();
            if (!inner.isString() || hex.size() != 24 ||
                !bson_oid_is_valid(hex.data(), hex.size()))
            {
                malformed("$oid needs a 24 character hex string");
            }
            bson_oid_t oid{};
            bson_oid_init_from_string(&oid, std::string(hex).c_str());
            requireAppendOk(bson_append_oid(doc, key, keyLength, &oid),
                            what, key);
            return true;
        }
        if (name == "$numberInt")
        {
            int64_t parsed = 0;
            if (!inner.isString() ||
                !parseInt64Strict(inner.asStringView(), parsed) ||
                parsed < (std::numeric_limits<int32_t>::min)() ||
                parsed > (std::numeric_limits<int32_t>::max)())
            {
                malformed("$numberInt needs an int32 string");
            }
            requireAppendOk(
                bson_append_int32(doc, key, keyLength,
                                  static_cast<int32_t>(parsed)),
                what, key);
            return true;
        }
        if (name == "$numberLong")
        {
            int64_t parsed = 0;
            if (!inner.isString() ||
                !parseInt64Strict(inner.asStringView(), parsed))
            {
                malformed("$numberLong needs an int64 string");
            }
            requireAppendOk(bson_append_int64(doc, key, keyLength, parsed),
                            what, key);
            return true;
        }
        if (name == "$numberDouble")
        {
            if (!inner.isString())
            {
                malformed("$numberDouble needs a string");
            }
            const std::string_view text = inner.asStringView();
            double parsed = 0;
            if (text == "Infinity")
            {
                parsed = (std::numeric_limits<double>::infinity)();
            }
            else if (text == "-Infinity")
            {
                parsed = -(std::numeric_limits<double>::infinity)();
            }
            else if (text == "NaN")
            {
                parsed = (std::numeric_limits<double>::quiet_NaN)();
            }
            else
            {
                try
                {
                    parsed = drogon::utils::fromString<double>(
                        std::string(text));
                }
                catch (...)
                {
                    malformed("$numberDouble needs a double string");
                }
            }
            requireAppendOk(bson_append_double(doc, key, keyLength, parsed),
                            what, key);
            return true;
        }
        if (name == "$numberDecimal")
        {
            bson_decimal128_t dec{};
            if (!inner.isString() ||
                !bson_decimal128_from_string(std::string(inner.asStringView()).c_str(),
                                             &dec))
            {
                malformed("$numberDecimal needs a decimal128 string");
            }
            requireAppendOk(
                bson_append_decimal128(doc, key, keyLength, &dec), what, key);
            return true;
        }
        if (name == "$date")
        {
            int64_t ms = 0;
            bool ok = false;
            if (inner.isString())
            {
                ok = parseIso8601ToMs(inner.asStringView(), ms);
            }
            else if (inner.isIntegral())
            {
                ms = inner.asInt64();
                ok = true;
            }
            else if (inner.isObject() && inner.isMember("$numberLong") &&
                     inner.members().size() == 1)
            {
                const JsonValue &msValue = inner["$numberLong"];
                ok = msValue.isString() &&
                     parseInt64Strict(msValue.asStringView(), ms);
            }
            if (!ok)
            {
                malformed("$date needs an ISO string or millisecond count");
            }
            requireAppendOk(bson_append_date_time(doc, key, keyLength, ms),
                            what, key);
            return true;
        }
        if (name == "$timestamp")
        {
            if (!inner.isObject() || inner.members().size() != 2 ||
                !inner.isMember("t") || !inner.isMember("i") ||
                !inner["t"].isIntegral() || !inner["i"].isIntegral())
            {
                malformed("$timestamp needs integer t and i fields");
            }
            requireAppendOk(bson_append_timestamp(
                                doc, key, keyLength,
                                static_cast<uint32_t>(inner["t"].asUInt64()),
                                static_cast<uint32_t>(inner["i"].asUInt64())),
                            what, key);
            return true;
        }
        if (name == "$undefined")
        {
            if (!inner.isBool() || !inner.asBool())
            {
                malformed("$undefined needs the value true");
            }
            requireAppendOk(
                bson_append_undefined(doc, key, keyLength), what, key);
            return true;
        }
        if (name == "$binary")
        {
            if (!inner.isObject() || inner.members().size() != 2 ||
                !inner.isMember("base64") || !inner.isMember("subType") ||
                !inner["base64"].isString() || !inner["subType"].isString())
            {
                malformed("$binary needs string base64 and subType fields");
            }
            const std::string_view encoded = inner["base64"].asStringView();
            const std::string_view subtypeText = inner["subType"].asStringView();
            int64_t subtype = 0;
            bool subtypeOk = subtypeText.size() == 2;
            if (subtypeOk)
            {
                for (char c : subtypeText)
                {
                    subtype *= 16;
                    if (c >= '0' && c <= '9')
                    {
                        subtype += c - '0';
                    }
                    else if (c >= 'a' && c <= 'f')
                    {
                        subtype += c - 'a' + 10;
                    }
                    else if (c >= 'A' && c <= 'F')
                    {
                        subtype += c - 'A' + 10;
                    }
                    else
                    {
                        subtypeOk = false;
                        break;
                    }
                }
            }
            bool alphabetOk = subtypeOk;
            for (char c : encoded)
            {
                const bool valid = (c >= 'A' && c <= 'Z') ||
                                   (c >= 'a' && c <= 'z') ||
                                   (c >= '0' && c <= '9') || c == '+' ||
                                   c == '/' || c == '=';
                if (!valid)
                {
                    alphabetOk = false;
                    break;
                }
            }
            if (!alphabetOk)
            {
                malformed("$binary has invalid base64 or subType");
            }
            const std::vector<char> decoded =
                drogon::utils::base64DecodeToVector(encoded);
            requireAppendOk(bson_append_binary(
                                doc, key, keyLength,
                                static_cast<bson_subtype_t>(subtype),
                                reinterpret_cast<const uint8_t *>(
                                    decoded.data()),
                                static_cast<uint32_t>(decoded.size())),
                            what, key);
            return true;
        }
        return false;
    }
    if (members.size() == 2 && value.isMember("$regex") &&
        value.isMember("$options") && value["$regex"].isString() &&
        value["$options"].isString())
    {
        const std::string pattern(value["$regex"].asString());
        const std::string options(value["$options"].asString());
        if (pattern.find('\0') != std::string::npos ||
            options.find('\0') != std::string::npos)
        {
            malformed("$regex pattern and options must not contain NUL");
        }
        requireAppendOk(bson_append_regex(doc, key, keyLength,
                                          pattern.c_str(), options.c_str()),
                        what, key);
        return true;
    }
    return false;
}

void appendJsonValue(bson_t *doc,
                     const char *key,
                     int keyLength,
                     const JsonValue &value,
                     const char *what);

void appendObjectFields(bson_t *doc, const JsonValue &object, const char *what)
{
    for (const auto &member : object.members())
    {
        const std::string &name = member.first;
        if (name.find('\0') != std::string::npos)
        {
            throwUnrepresentable(what, "object key contains a NUL byte");
        }
        appendJsonValue(doc, name.data(),
                        static_cast<int>(name.size()), member.second, what);
    }
}

void appendJsonValue(bson_t *doc,
                     const char *key,
                     int keyLength,
                     const JsonValue &value,
                     const char *what)
{
    switch (value.type())
    {
        case JsonValue::Type::Null:
            requireAppendOk(bson_append_null(doc, key, keyLength), what, key);
            return;
        case JsonValue::Type::Bool:
            requireAppendOk(
                bson_append_bool(doc, key, keyLength, value.asBool()),
                what, key);
            return;
        case JsonValue::Type::Int:
        {
            const int64_t parsed = value.asInt64();
            if (parsed >= (std::numeric_limits<int32_t>::min)() &&
                parsed <= (std::numeric_limits<int32_t>::max)())
            {
                requireAppendOk(bson_append_int32(doc, key, keyLength,
                                                  static_cast<int32_t>(parsed)),
                                what, key);
            }
            else
            {
                requireAppendOk(bson_append_int64(doc, key, keyLength, parsed),
                                what, key);
            }
            return;
        }
        case JsonValue::Type::UInt:
        {
            const uint64_t parsed = value.asUInt64();
            if (parsed <= static_cast<uint64_t>(
                              (std::numeric_limits<int32_t>::max)()))
            {
                requireAppendOk(bson_append_int32(doc, key, keyLength,
                                                  static_cast<int32_t>(parsed)),
                                what, key);
            }
            else if (parsed <= static_cast<uint64_t>(
                                   (std::numeric_limits<int64_t>::max)()))
            {
                requireAppendOk(bson_append_int64(doc, key, keyLength,
                                                  static_cast<int64_t>(parsed)),
                                what, key);
            }
            else
            {
                throwUnrepresentable(
                    what, "unsigned integer exceeds the int64 range");
            }
            return;
        }
        case JsonValue::Type::Double:
        {
            const double parsed = value.asDouble();
            if (!std::isfinite(parsed))
            {
                throwUnrepresentable(what,
                                     "non-finite double has no JSON form");
            }
            requireAppendOk(bson_append_double(doc, key, keyLength, parsed),
                            what, key);
            return;
        }
        case JsonValue::Type::String:
        {
            const std::string_view text = value.asStringView();
            if (text.size() >
                static_cast<size_t>((std::numeric_limits<int32_t>::max)()) ||
                !bson_utf8_validate(text.data(), text.size(), false))
            {
                throwUnrepresentable(what, "string is not valid UTF-8");
            }
            requireAppendOk(bson_append_utf8(doc, key, keyLength, text.data(),
                                             static_cast<int>(text.size())),
                            what, key);
            return;
        }
        case JsonValue::Type::Array:
        {
            bson_t child{};
            if (!bson_append_array_begin(doc, key, keyLength, &child))
            {
                throwUnrepresentable(what, key);
            }
            const auto &elements = value.elements();
            for (size_t i = 0; i < elements.size(); ++i)
            {
                const std::string index = std::to_string(i);
                appendJsonValue(&child, index.c_str(),
                                static_cast<int>(index.size()), elements[i],
                                what);
            }
            requireAppendOk(bson_append_array_end(doc, &child), what, key);
            return;
        }
        case JsonValue::Type::Object:
        {
            if (appendExtendedWrapper(doc, key, keyLength, value, what))
            {
                return;
            }
            bson_t child{};
            if (!bson_append_document_begin(doc, key, keyLength, &child))
            {
                throwUnrepresentable(what, key);
            }
            appendObjectFields(&child, value, what);
            requireAppendOk(bson_append_document_end(doc, &child), what, key);
            return;
        }
    }
    throwUnrepresentable(what, "unsupported JsonValue type");
}

BsonPtr jsonToBson(const JsonValue &value, const char *what)
{
    const JsonValue emptyObject(JsonValue::Type::Object);
    const JsonValue &object = value.isNull() ? emptyObject : value;
    if (!object.isObject())
    {
        throw MongoException(MongoErrorCode::kInvalidArgument,
                             std::string(what) +
                                 " must be a JSON object (or null)");
    }
    {
        size_t nodes = 0;
        validateJsonLimits(object, 1, nodes, what);
    }
    BsonPtr doc(bson_new());
    if (!doc)
    {
        throw MongoException(MongoErrorCode::kInternalError,
                             "failed to allocate BSON document");
    }
    appendObjectFields(doc.get(), object, what);
    uint32_t length = 0;
    std::memcpy(&length, bson_get_data(doc.get()), sizeof(length));
    if (length > kMaxBsonJsonBytes)
    {
        throw MongoException(
            MongoErrorCode::kConversionError,
            std::string(what) +
                " exceeds maximum BSON document size (16 MiB)");
    }
    return doc;
}
JsonValue bsonExtendedJsonFallback(const bson_iter_t *iter)
{
    StackBson single;
    if (!bson_append_iter(single.get(), "v", -1, iter))
    {
        throw MongoException(MongoErrorCode::kConversionError,
                             "failed to copy BSON field for conversion");
    }
    BsonStringPtr text(bson_as_relaxed_extended_json(single.get(), nullptr));
    if (!text)
    {
        throw MongoException(MongoErrorCode::kConversionError,
                             "bson_as_relaxed_extended_json failed");
    }
    JsonValue parsed;
    std::string errs;
    const char *begin = text.get();
    if (!JsonValue::tryParse(std::string_view(begin, std::strlen(begin)),
                             parsed, &errs) ||
        !parsed.isObject() || !parsed.isMember("v"))
    {
        throw MongoException(MongoErrorCode::kConversionError,
                             "failed to parse BSON field JSON: " + errs);
    }
    return parsed["v"];
}

void formatRelaxedDateMs(int64_t ms, char *buf, size_t bufSize)
{
    const int64_t days = ms / 86400000LL;
    int64_t rem = ms % 86400000LL;
    const int hour = static_cast<int>(rem / 3600000LL);
    rem %= 3600000LL;
    const int minute = static_cast<int>(rem / 60000LL);
    rem %= 60000LL;
    const int second = static_cast<int>(rem / 1000LL);
    const int millis = static_cast<int>(rem % 1000LL);
    const int64_t z = days + 719468;
    const int64_t era = z / 146097;
    const unsigned doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe =
        (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t year = static_cast<int64_t>(yoe) + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    const unsigned day = doy - (153 * mp + 2) / 5 + 1;
    const unsigned month = mp < 10 ? mp + 3 : mp - 9;
    year += month <= 2;
    std::snprintf(buf,
                  bufSize,
                  "%04lld-%02u-%02uT%02d:%02d:%02d.%03dZ",
                  static_cast<long long>(year),
                  month,
                  day,
                  hour,
                  minute,
                  second,
                  millis);
}

JsonValue bsonValueFromIter(const bson_iter_t *iter,
                            size_t depth,
                            size_t &nodes)
{
    if (depth > kMaxJsonDepth || ++nodes > kMaxJsonNodes)
    {
        throw MongoException(MongoErrorCode::kConversionError,
                             "BSON document exceeds maximum depth/node count");
    }
    switch (bson_iter_type(iter))
    {
        case BSON_TYPE_DOUBLE:
        {
            const double parsed = bson_iter_double(iter);
            if (!std::isfinite(parsed))
            {
                JsonValue wrapper(JsonValue::Type::Object);
                wrapper.insertOrAssign(
                    "$numberDouble",
                    JsonValue(parsed != parsed
                                  ? "NaN"
                                  : (parsed > 0 ? "Infinity" : "-Infinity")));
                return wrapper;
            }
            return JsonValue(parsed);
        }
        case BSON_TYPE_INT32:
            return JsonValue(static_cast<int64_t>(bson_iter_int32(iter)));
        case BSON_TYPE_INT64:
            return JsonValue(bson_iter_int64(iter));
        case BSON_TYPE_UTF8:
        {
            uint32_t length = 0;
            const char *text = bson_iter_utf8(iter, &length);
            if (!text)
            {
                throw MongoException(MongoErrorCode::kConversionError,
                                     "BSON string field is corrupt");
            }
            return JsonValue(std::string(text, length));
        }
        case BSON_TYPE_BOOL:
            return JsonValue(bson_iter_bool(iter));
        case BSON_TYPE_NULL:
            return JsonValue();
        case BSON_TYPE_OID:
        {
            char buf[25];
            bson_oid_to_string(bson_iter_oid(iter), buf);
            JsonValue wrapper(JsonValue::Type::Object);
            wrapper.insertOrAssign("$oid", JsonValue(std::string(buf)));
            return wrapper;
        }
        case BSON_TYPE_DOCUMENT:
        {
            bson_iter_t child;
            bson_iter_recurse(iter, &child);
            JsonValue object(JsonValue::Type::Object);
            while (bson_iter_next(&child))
            {
                JsonValue field =
                    bsonValueFromIter(&child, depth + 1, nodes);
                object.insertOrAssign(
                    std::string_view(bson_iter_key(&child)),
                    std::move(field));
            }
            return object;
        }
        case BSON_TYPE_ARRAY:
        {
            bson_iter_t child;
            bson_iter_recurse(iter, &child);
            JsonValue array(JsonValue::Type::Array);
            while (bson_iter_next(&child))
            {
                array.append(bsonValueFromIter(&child, depth + 1, nodes));
            }
            return array;
        }
        case BSON_TYPE_DATE_TIME:
        {
            constexpr int64_t kMaxRelaxedDateMs = 253402300799999LL;
            const int64_t ms = bson_iter_date_time(iter);
            JsonValue wrapper(JsonValue::Type::Object);
            if (ms >= 0 && ms <= kMaxRelaxedDateMs)
            {
                char buf[32];
                formatRelaxedDateMs(ms, buf, sizeof(buf));
                wrapper.insertOrAssign("$date", JsonValue(std::string(buf)));
            }
            else
            {
                JsonValue inner(JsonValue::Type::Object);
                inner.insertOrAssign("$numberLong",
                                     JsonValue(std::to_string(ms)));
                wrapper.insertOrAssign("$date", std::move(inner));
            }
            return wrapper;
        }
        case BSON_TYPE_BINARY:
        {
            bson_subtype_t subtype = BSON_SUBTYPE_BINARY;
            const uint8_t *data = nullptr;
            uint32_t len = 0;
            bson_iter_binary(iter, &subtype, &data, &len);
            std::string encoded;
            if (data && len > 0)
            {
                const uint8_t *encData = data;
                uint32_t encLen = len;
                if (subtype == BSON_SUBTYPE_BINARY_OLD && len > 4)
                {
                    encData = data + 4;
                    encLen = len - 4;
                }
                encoded = drogon::utils::base64Encode(
                    reinterpret_cast<const unsigned char *>(encData),
                    encLen);
            }
            char subBuf[8];
            std::snprintf(subBuf,
                          sizeof(subBuf),
                          "%02x",
                          static_cast<unsigned>(subtype));
            JsonValue inner(JsonValue::Type::Object);
            inner.insertOrAssign("base64", JsonValue(std::move(encoded)));
            inner.insertOrAssign("subType", JsonValue(std::string(subBuf)));
            JsonValue wrapper(JsonValue::Type::Object);
            wrapper.insertOrAssign("$binary", std::move(inner));
            return wrapper;
        }
        case BSON_TYPE_DECIMAL128:
        {
            bson_decimal128_t dec;
            bson_iter_decimal128(iter, &dec);
            char buf[64];
            const char *text = bson_decimal128_to_string(&dec, buf);
            JsonValue wrapper(JsonValue::Type::Object);
            wrapper.insertOrAssign(
                "$numberDecimal",
                JsonValue(std::string(text ? text : buf)));
            return wrapper;
        }
        case BSON_TYPE_TIMESTAMP:
        {
            uint32_t t = 0;
            uint32_t inc = 0;
            bson_iter_timestamp(iter, &t, &inc);
            JsonValue inner(JsonValue::Type::Object);
            inner.insertOrAssign("t",
                                 JsonValue(static_cast<int64_t>(t)));
            inner.insertOrAssign("i",
                                 JsonValue(static_cast<int64_t>(inc)));
            JsonValue wrapper(JsonValue::Type::Object);
            wrapper.insertOrAssign("$timestamp", std::move(inner));
            return wrapper;
        }
        case BSON_TYPE_REGEX:
        {
            const char *options = nullptr;
            const char *pattern = bson_iter_regex(iter, &options);
            JsonValue wrapper(JsonValue::Type::Object);
            wrapper.insertOrAssign(
                "$regex",
                JsonValue(pattern ? std::string(pattern) : std::string{}));
            wrapper.insertOrAssign(
                "$options",
                JsonValue(options ? std::string(options) : std::string{}));
            return wrapper;
        }
        case BSON_TYPE_CODE:
        {
            uint32_t len = 0;
            const char *code = bson_iter_code(iter, &len);
            JsonValue wrapper(JsonValue::Type::Object);
            wrapper.insertOrAssign(
                "$code",
                JsonValue(code ? std::string(code, len) : std::string{}));
            return wrapper;
        }
        case BSON_TYPE_UNDEFINED:
        {
            JsonValue wrapper(JsonValue::Type::Object);
            wrapper.insertOrAssign("$undefined", JsonValue(true));
            return wrapper;
        }
        case BSON_TYPE_MINKEY:
        {
            JsonValue wrapper(JsonValue::Type::Object);
            wrapper.insertOrAssign("$minKey",
                                   JsonValue(static_cast<int64_t>(1)));
            return wrapper;
        }
        case BSON_TYPE_MAXKEY:
        {
            JsonValue wrapper(JsonValue::Type::Object);
            wrapper.insertOrAssign("$maxKey",
                                   JsonValue(static_cast<int64_t>(1)));
            return wrapper;
        }
        case BSON_TYPE_SYMBOL:
        {
            uint32_t len = 0;
            const char *text = bson_iter_utf8(iter, &len);
            return JsonValue(text ? std::string(text, len) : std::string{});
        }
        default:
            return bsonExtendedJsonFallback(iter);
    }
}

JsonValue bsonToJson(const bson_t *doc)
{
    if (!doc)
    {
        throw MongoException(MongoErrorCode::kConversionError,
                             "null BSON document");
    }
    bson_iter_t iter;
    bson_iter_init(&iter, doc);
    JsonValue object(JsonValue::Type::Object);
    size_t nodes = 0;
    while (bson_iter_next(&iter))
    {
        JsonValue field = bsonValueFromIter(&iter, 2, nodes);
        object.insertOrAssign(std::string_view(bson_iter_key(&iter)),
                              std::move(field));
    }
    return object;
}

int64_t replyCount(const bson_t *reply, const char *key)
{
    bson_iter_t iter;
    if (!bson_iter_init_find(&iter, reply, key))
    {
        return 0;
    }
    switch (bson_iter_type(&iter))
    {
        case BSON_TYPE_INT32:
            return bson_iter_int32(&iter);
        case BSON_TYPE_INT64:
            return bson_iter_int64(&iter);
        case BSON_TYPE_DOUBLE:
            return static_cast<int64_t>(bson_iter_double(&iter));
        default:
            return 0;
    }
}

std::string idToString(const bson_t *doc, const char *key)
{
    bson_iter_t iter;
    if (!bson_iter_init_find(&iter, doc, key))
    {
        return "";
    }
    switch (bson_iter_type(&iter))
    {
        case BSON_TYPE_OID:
        {
            char buf[25];
            bson_oid_to_string(bson_iter_oid(&iter), buf);
            return std::string(buf);
        }
        case BSON_TYPE_UTF8:
        {
            uint32_t len = 0;
            const char *s = bson_iter_utf8(&iter, &len);
            return s ? std::string(s, len) : std::string();
        }
        case BSON_TYPE_INT32:
            return std::to_string(bson_iter_int32(&iter));
        case BSON_TYPE_INT64:
            return std::to_string(bson_iter_int64(&iter));
        case BSON_TYPE_DOUBLE:
            return stringifyJson(JsonValue(bson_iter_double(&iter)));
        case BSON_TYPE_BOOL:
            return bson_iter_bool(&iter) ? "true" : "false";
        case BSON_TYPE_DOCUMENT:
        case BSON_TYPE_ARRAY:
        {
            size_t nodes = 0;
            JsonValue parsed = bsonValueFromIter(&iter, 2, nodes);
            if (parsed.isObject() && parsed.isMember("$oid") &&
                parsed["$oid"].isString())
            {
                return parsed["$oid"].asString();
            }
            return stringifyJson(parsed);
        }
        default:
        {
            size_t nodes = 0;
            JsonValue parsed = bsonValueFromIter(&iter, 2, nodes);
            if (parsed.isObject() && parsed.isMember("$oid") &&
                parsed["$oid"].isString())
            {
                return parsed["$oid"].asString();
            }
            return stringifyJson(parsed);
        }
    }
}

CollectionPtr getCollection(mongoc_client_t *client,
                            const std::string &db,
                            const std::string &collection)
{
    CollectionPtr coll(
        mongoc_client_get_collection(client, db.c_str(), collection.c_str()));
    if (!coll)
    {
        throw MongoException(
            MongoErrorCode::kInternalError,
            "mongoc_client_get_collection failed for db.collection: " + db +
                "." + collection);
    }
    return coll;
}

void appendInt64(bson_t *doc, const char *key, int64_t value)
{
    if (!bson_append_int64(doc, key, -1, value))
    {
        throw MongoException(MongoErrorCode::kInternalError,
                             std::string("failed to build BSON options (") +
                                 key + ")");
    }
}
class ClientGuard
{
  public:
    explicit ClientGuard(mongoc_client_pool_t *pool) : pool_(pool)
    {
        auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(kPoolPopTimeoutMs);
        thread_local std::mt19937_64 rng(
            static_cast<uint64_t>(
                std::chrono::steady_clock::now().time_since_epoch().count()) ^
            static_cast<uint64_t>(
                std::hash<std::thread::id>{}(std::this_thread::get_id())));
        int64_t delayMs = 5;
        while (!(client_ = mongoc_client_pool_try_pop(pool)))
        {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline)
            {
                throw MongoException(
                    MongoErrorCode::kConnection,
                    "timed out waiting for a pooled MongoDB client "
                    "(pool exhausted or pool closing)");
            }
            const int64_t remainingMs =
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    deadline - now)
                    .count();
            int64_t sleepMs =
                delayMs + static_cast<int64_t>(rng() % 5);
            if (sleepMs > remainingMs)
            {
                sleepMs = remainingMs;
            }
            if (sleepMs < 1)
            {
                sleepMs = 1;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(sleepMs));
            delayMs = delayMs * 2 > 50 ? 50 : delayMs * 2;
        }
    }
    ~ClientGuard()
    {
        if (client_)
        {
            mongoc_client_pool_push(pool_, client_);
        }
    }
    ClientGuard(const ClientGuard &) = delete;
    ClientGuard &operator=(const ClientGuard &) = delete;
    mongoc_client_t *client() const
    {
        return client_;
    }

  private:
    mongoc_client_pool_t *pool_;
    mongoc_client_t *client_{nullptr};
};
void requireDbColl(const std::string &db, const std::string &collection)
{
    auto invalid = [](const char *what) {
        throw MongoException(MongoErrorCode::kInvalidArgument,
                             std::string("invalid ") + what + " name");
    };
    if (db.empty() || collection.empty())
    {
        throw MongoException(
            MongoErrorCode::kInvalidArgument,
            "database and collection names must be non-empty");
    }
    for (char c : db)
    {
        auto u = static_cast<unsigned char>(c);
        if (u < 0x20 || u == 0x7F)
        {
            invalid("database");
        }
        switch (c)
        {
            case '/':
            case '\\':
            case '.':
            case '"':
            case '$':
            case '*':
            case '<':
            case '>':
            case ':':
            case '|':
            case '?':
                invalid("database");
            default:
                break;
        }
    }
    for (char c : collection)
    {
        auto u = static_cast<unsigned char>(c);
        if (u < 0x20 || u == 0x7F || c == '$')
        {
            invalid("collection");
        }
    }
    if (collection.rfind("system.", 0) == 0)
    {
        throw MongoException(
            MongoErrorCode::kInvalidArgument,
            "collection names starting with \"system.\" are reserved");
    }
}
BsonPtr makeUpsertOpts(bool upsert)
{
    BsonPtr opts(bson_new());
    if (upsert && !bson_append_bool(opts.get(), "upsert", -1, true))
    {
        throw MongoException(MongoErrorCode::kInternalError,
                             "failed to build update options (upsert)");
    }
    return opts;
}
}

std::shared_ptr<MongoClient> MongoClient::newMongoClient(
    const std::string &connInfo)
{
    return std::make_shared<MongoClientImpl>(connInfo);
}

MongoClientImpl::MongoClientImpl(const std::string &connInfo)
{
    ensureMongocInit();
    bson_error_t error{};
    uri_ = mongoc_uri_new_with_error(connInfo.c_str(), &error);
    if (!uri_)
    {
        throw MongoException(
            MongoErrorCode::kInvalidArgument,
            "invalid MongoDB URI: " + redactUriUserinfo(error.message));
    }
    pool_ = mongoc_client_pool_new(uri_);
    if (!pool_)
    {
        mongoc_uri_destroy(uri_);
        uri_ = nullptr;
        throw MongoException(
            MongoErrorCode::kConnection,
            "failed to create MongoDB connection pool (invalid URI options?)");
    }
    mongoc_client_pool_set_error_api(pool_, 2);
}

MongoClientImpl::~MongoClientImpl()
{
    if (pool_)
    {
        mongoc_client_pool_destroy(pool_);
    }
    if (uri_)
    {
        mongoc_uri_destroy(uri_);
    }
}

void MongoClientImpl::runPooled(MongoResultCallback &&resultCallback,
                                MongoExceptionCallback &&exceptionCallback,
                                const Operation &operation)
{
    MongoResult result;
    std::optional<MongoException> error;
    {
        try
        {
            ClientGuard guard(pool_);
            result = operation(guard.client());
            result.setOk(true);
        }
        catch (const MongoException &e)
        {
            error = e;
        }
        catch (const std::exception &e)
        {
            error = MongoException(MongoErrorCode::kInternalError, e.what());
        }
        catch (...)
        {
            error = MongoException(
                MongoErrorCode::kInternalError,
                "unknown error during MongoDB operation");
        }
    }
    if (error)
    {
        if (exceptionCallback)
        {
            invokeCallbackSafely([&]() { exceptionCallback(*error); },
                                 "exception");
        }
    }
    else if (resultCallback)
    {
        invokeCallbackSafely([&]() { resultCallback(result); }, "result");
    }
}

void MongoClientImpl::launch(MongoResultCallback &&resultCallback,
                             MongoExceptionCallback &&exceptionCallback,
                             Operation operation,
                             size_t payloadBytes)
{
    const size_t configured = maxInFlight_.load();
    // When the user did not set maxInFlight, an internal soft cap applies
    // (internalDefaultInFlightCap): operations are ALWAYS counted now so
    // one MongoDB client cannot occupy every shared-executor worker with
    // pool-pop/operation waits and starve the other NoSQL clients sharing
    // the process-wide pool. setMaxInFlight() overrides the cap.
    const size_t limit =
        configured > 0 ? configured : internalDefaultInFlightCap();
    if (inFlightOps_.fetch_add(1) >= limit)
    {
        inFlightOps_.fetch_sub(1);
        if (exceptionCallback)
        {
            invokeCallbackSafely(
                [&]() {
                    exceptionCallback(MongoException(
                        MongoErrorCode::kOverloaded,
                        configured > 0
                            ? "MongoDB operation rejected: maxInFlight "
                              "reached"
                            : "MongoDB operation rejected: internal "
                              "in-flight cap reached (call "
                              "setMaxInFlight() to raise it)"));
                },
                "exception");
        }
        return;
    }
    auto self = shared_from_this();
    auto onRejected = exceptionCallback;
    const bool submitted = sharedBoundedExecutor().trySubmit(
        [self,
         resultCallback = std::move(resultCallback),
         exceptionCallback = std::move(exceptionCallback),
         operation = std::move(operation)]() mutable {
            try
            {
                self->runPooled(std::move(resultCallback),
                                std::move(exceptionCallback), operation);
            }
            catch (...)
            {
            }
            self->inFlightOps_.fetch_sub(1);
        },
        payloadBytes);
    if (!submitted)
    {
        inFlightOps_.fetch_sub(1);
        if (onRejected)
        {
            invokeCallbackSafely(
                [&]() {
                    onRejected(MongoException(
                        MongoErrorCode::kOverloaded,
                        "MongoDB operation rejected: shared worker pool is "
                        "overloaded"));
                },
                "exception");
        }
    }
}

void MongoClientImpl::setMaxInFlight(size_t maxInFlight)
{
    maxInFlight_.store(maxInFlight);
}

void MongoClientImpl::ping(MongoResultCallback &&resultCallback,
                           MongoExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this](mongoc_client_t *client) { return doPing(client); });
}

void MongoClientImpl::insertOne(const std::string &db,
                                const std::string &collection,
                                const JsonValue &document,
                                MongoResultCallback &&resultCallback,
                                MongoExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, db, collection, document](mongoc_client_t *client) {
               return doInsert(client, db, collection, document);
           },
           estimateJsonPayloadBytes(document) + db.size() +
               collection.size());
}

void MongoClientImpl::insertMany(const std::string &db,
                                 const std::string &collection,
                                 const std::vector<JsonValue> &documents,
                                 MongoResultCallback &&resultCallback,
                                 MongoExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, db, collection, documents](mongoc_client_t *client) {
               return doInsertMany(client, db, collection, documents);
           },
           estimateJsonPayloadBytes(documents) + db.size() +
               collection.size());
}

void MongoClientImpl::find(const std::string &db,
                           const std::string &collection,
                           const JsonValue &filter,
                           MongoResultCallback &&resultCallback,
                           MongoExceptionCallback &&exceptionCallback,
                           size_t maxDocs)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, db, collection, filter, maxDocs](mongoc_client_t *client) {
               return doFind(client, db, collection, filter, maxDocs, 0,
                             JsonValue());
           },
           estimateJsonPayloadBytes(filter) + db.size() +
               collection.size());
}

void MongoClientImpl::find(const std::string &db,
                           const std::string &collection,
                           const JsonValue &filter,
                           MongoResultCallback &&resultCallback,
                           MongoExceptionCallback &&exceptionCallback,
                           size_t maxDocs,
                           size_t skip,
                           const JsonValue &sort)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, db, collection, filter, maxDocs, skip, sort](
               mongoc_client_t *client) {
               return doFind(client, db, collection, filter, maxDocs, skip,
                             sort);
           },
           estimateJsonPayloadBytes(filter) +
               estimateJsonPayloadBytes(sort) + db.size() +
               collection.size());
}

void MongoClientImpl::findOne(const std::string &db,
                              const std::string &collection,
                              const JsonValue &filter,
                              MongoResultCallback &&resultCallback,
                              MongoExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, db, collection, filter](mongoc_client_t *client) {
               return doFind(client, db, collection, filter, 1, 0,
                             JsonValue());
           },
           estimateJsonPayloadBytes(filter) + db.size() +
               collection.size());
}

void MongoClientImpl::updateOne(const std::string &db,
                                const std::string &collection,
                                const JsonValue &filter,
                                const JsonValue &update,
                                MongoResultCallback &&resultCallback,
                                MongoExceptionCallback &&exceptionCallback,
                                bool upsert)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, db, collection, filter, update, upsert](
               mongoc_client_t *client) {
               return doUpdate(client, db, collection, filter, update,
                               upsert, false);
           },
           estimateJsonPayloadBytes(filter) +
               estimateJsonPayloadBytes(update) + db.size() +
               collection.size());
}

void MongoClientImpl::updateMany(const std::string &db,
                                 const std::string &collection,
                                 const JsonValue &filter,
                                 const JsonValue &update,
                                 MongoResultCallback &&resultCallback,
                                 MongoExceptionCallback &&exceptionCallback,
                                 bool upsert)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, db, collection, filter, update, upsert](
               mongoc_client_t *client) {
               return doUpdate(client, db, collection, filter, update,
                               upsert, true);
           },
           estimateJsonPayloadBytes(filter) +
               estimateJsonPayloadBytes(update) + db.size() +
               collection.size());
}

void MongoClientImpl::deleteOne(const std::string &db,
                                const std::string &collection,
                                const JsonValue &filter,
                                MongoResultCallback &&resultCallback,
                                MongoExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, db, collection, filter](mongoc_client_t *client) {
               return doDelete(client, db, collection, filter, false);
           },
           estimateJsonPayloadBytes(filter) + db.size() +
               collection.size());
}

void MongoClientImpl::deleteMany(const std::string &db,
                                 const std::string &collection,
                                 const JsonValue &filter,
                                 MongoResultCallback &&resultCallback,
                                 MongoExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, db, collection, filter](mongoc_client_t *client) {
               return doDelete(client, db, collection, filter, true);
           },
           estimateJsonPayloadBytes(filter) + db.size() +
               collection.size());
}

MongoResult MongoClientImpl::doPing(mongoc_client_t *client)
{
    BsonPtr command(bson_new());
    if (!bson_append_int32(command.get(), "ping", -1, 1))
    {
        throw MongoException(MongoErrorCode::kInternalError,
                             "failed to build ping command");
    }
    StackBson reply;
    bson_error_t error{};
    if (!mongoc_client_command_simple(client, "admin", command.get(),
                                       nullptr, reply.get(), &error))
    {
        throw makeException(error, "ping");
    }
    return MongoResult();
}

MongoResult MongoClientImpl::doInsert(mongoc_client_t *client,
                                      const std::string &db,
                                      const std::string &collection,
                                      const JsonValue &document)
{
    requireDbColl(db, collection);
    auto doc = jsonToBson(document, "document");
    auto coll = getCollection(client, db, collection);
    StackBson reply;
    bson_error_t error{};
    if (!mongoc_collection_insert_one(coll.get(), doc.get(), nullptr,
                                       reply.get(), &error))
    {
        throw makeException(error, "insertOne");
    }
    MongoResult result;
    auto id = idToString(doc.get(), "_id");
    auto inserted = replyCount(reply.get(), "insertedCount");
    result.setInsertedCount(inserted > 0 ? inserted : 1);
    if (!id.empty())
    {
        result.setInsertedIds({id});
        result.setInsertedId(std::move(id));
    }
    return result;
}

MongoResult MongoClientImpl::doInsertMany(
    mongoc_client_t *client,
    const std::string &db,
    const std::string &collection,
    const std::vector<JsonValue> &documents)
{
    requireDbColl(db, collection);
    if (documents.empty())
    {
        throw MongoException(MongoErrorCode::kInvalidArgument,
                             "insertMany requires at least one document");
    }
    std::vector<BsonPtr> docs;
    docs.reserve(documents.size());
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wignored-attributes"
#endif
    std::vector<const bson_t *> ptrs;
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif
    ptrs.reserve(documents.size());
    for (const auto &document : documents)
    {
        docs.push_back(jsonToBson(document, "document"));
        ptrs.push_back(docs.back().get());
    }
    auto coll = getCollection(client, db, collection);
    StackBson reply;
    bson_error_t error{};
    if (!mongoc_collection_insert_many(coll.get(), ptrs.data(),
                                       ptrs.size(), nullptr, reply.get(),
                                       &error))
    {
        throw makeException(error, "insertMany");
    }
    MongoResult result;
    auto inserted = replyCount(reply.get(), "insertedCount");
    result.setInsertedCount(inserted > 0
                                ? inserted
                                : static_cast<int64_t>(docs.size()));
    std::vector<std::string> ids;
    ids.reserve(docs.size());
    for (const auto &doc : docs)
    {
        ids.push_back(idToString(doc.get(), "_id"));
    }
    if (!ids.empty() && !ids.front().empty())
    {
        result.setInsertedId(ids.front());
    }
    result.setInsertedIds(std::move(ids));
    return result;
}

MongoResult MongoClientImpl::doFind(mongoc_client_t *client,
                                    const std::string &db,
                                    const std::string &collection,
                                    const JsonValue &filter,
                                    size_t maxDocs,
                                    size_t skip,
                                    const JsonValue &sort)
{
    requireDbColl(db, collection);
    if (maxDocs > kHardMaxDocs)
    {
        throw MongoException(
            MongoErrorCode::kInvalidArgument,
            "maxDocs exceeds the hard limit of " +
                std::to_string(kHardMaxDocs) +
                " documents; paginate with skip instead");
    }
    auto filterDoc = jsonToBson(filter, "filter");
    BsonPtr opts(bson_new());
    if (maxDocs > 0)
    {
        appendInt64(opts.get(), "limit", static_cast<int64_t>(maxDocs));
    }
    if (skip > 0)
    {
        appendInt64(opts.get(), "skip", static_cast<int64_t>(skip));
    }
    if (!sort.isNull())
    {
        auto sortDoc = jsonToBson(sort, "sort");
        if (!bson_append_document(opts.get(), "sort", -1, sortDoc.get()))
        {
            throw MongoException(MongoErrorCode::kInternalError,
                                 "failed to build find options (sort)");
        }
    }
    auto coll = getCollection(client, db, collection);
    CursorPtr cursor(mongoc_collection_find_with_opts(
        coll.get(), filterDoc.get(), opts.get(), nullptr));
    if (!cursor)
    {
        throw MongoException(MongoErrorCode::kInternalError,
                             "mongoc_collection_find_with_opts returned "
                             "null cursor");
    }
    std::vector<JsonValue> documents;
    if (maxDocs > 0)
    {
        documents.reserve((std::min)(maxDocs, size_t{4096}));
    }
    // Accumulated-byte bound: maxDocs==0 means "no count limit", which
    // used to mean the whole matching set was accumulated into memory.
    // The estimate is per-document (the same estimator the executor byte
    // admission uses); exceeding kMaxFindResultBytes fails the operation
    // with kTooLarge instead of growing without bound.
    size_t accumulatedBytes = 0;
    const bson_t *doc = nullptr;
    bool capped = false;
    while (mongoc_cursor_next(cursor.get(), &doc))
    {
        JsonValue converted = bsonToJson(doc);
        accumulatedBytes += estimateJsonPayloadBytes(converted);
        if (accumulatedBytes > kMaxFindResultBytes)
        {
            throw MongoException(
                MongoErrorCode::kTooLarge,
                "find result exceeds the 64 MiB accumulated-size cap; "
                "pass an explicit maxDocs and paginate with skip");
        }
        documents.push_back(std::move(converted));
        if (maxDocs > 0 && documents.size() >= maxDocs)
        {
            capped = true;
            break;
        }
    }
    if (!capped)
    {
        bson_error_t error{};
        if (mongoc_cursor_error(cursor.get(), &error))
        {
            throw makeException(error, "find");
        }
    }
    return MongoResult(std::move(documents));
}

void MongoClientImpl::findStream(const std::string &db,
                                 const std::string &collection,
                                 const JsonValue &filter,
                                 size_t maxDocs,
                                 size_t skip,
                                 const JsonValue &sort,
                                 MongoRowCallback &&rowCallback,
                                 MongoResultCallback &&resultCallback,
                                 MongoExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback),
           std::move(exceptionCallback),
           [this, db, collection, filter, maxDocs, skip, sort,
            rowCallback = std::move(rowCallback)](
               mongoc_client_t *client) mutable {
               return doFindStream(client,
                                   db,
                                   collection,
                                   filter,
                                   maxDocs,
                                   skip,
                                   sort,
                                   rowCallback);
           },
           estimateJsonPayloadBytes(filter) +
               estimateJsonPayloadBytes(sort) + db.size() +
               collection.size());
}

MongoResult MongoClientImpl::doFindStream(
    mongoc_client_t *client,
    const std::string &db,
    const std::string &collection,
    const JsonValue &filter,
    size_t maxDocs,
    size_t skip,
    const JsonValue &sort,
    const MongoRowCallback &rowCallback)
{
    requireDbColl(db, collection);
    if (maxDocs > kHardMaxDocs)
    {
        throw MongoException(
            MongoErrorCode::kInvalidArgument,
            "maxDocs exceeds the hard limit of " +
                std::to_string(kHardMaxDocs) +
                " documents; paginate with skip instead");
    }
    auto filterDoc = jsonToBson(filter, "filter");
    BsonPtr opts(bson_new());
    if (maxDocs > 0)
    {
        appendInt64(opts.get(), "limit", static_cast<int64_t>(maxDocs));
    }
    if (skip > 0)
    {
        appendInt64(opts.get(), "skip", static_cast<int64_t>(skip));
    }
    if (!sort.isNull())
    {
        auto sortDoc = jsonToBson(sort, "sort");
        if (!bson_append_document(opts.get(), "sort", -1, sortDoc.get()))
        {
            throw MongoException(MongoErrorCode::kInternalError,
                                 "failed to build find options (sort)");
        }
    }
    auto coll = getCollection(client, db, collection);
    CursorPtr cursor(mongoc_collection_find_with_opts(
        coll.get(), filterDoc.get(), opts.get(), nullptr));
    if (!cursor)
    {
        throw MongoException(MongoErrorCode::kInternalError,
                             "mongoc_collection_find_with_opts returned "
                             "null cursor");
    }
    size_t delivered = 0;
    const bson_t *doc = nullptr;
    bool capped = false;
    while (mongoc_cursor_next(cursor.get(), &doc))
    {
        JsonValue row = bsonToJson(doc);
        if (rowCallback)
        {
            try
            {
                rowCallback(row);
            }
            catch (const std::exception &e)
            {
                throw MongoException(
                    MongoErrorCode::kInternalError,
                    std::string("findStream row callback threw: ") +
                        e.what());
            }
            catch (...)
            {
                throw MongoException(
                    MongoErrorCode::kInternalError,
                    "findStream row callback threw unknown exception");
            }
        }
        ++delivered;
        if (maxDocs > 0 && delivered >= maxDocs)
        {
            capped = true;
            break;
        }
    }
    if (!capped)
    {
        bson_error_t error{};
        if (mongoc_cursor_error(cursor.get(), &error))
        {
            throw makeException(error, "findStream");
        }
    }
    MongoResult result;
    result.setMatchedCount(static_cast<int64_t>(delivered));
    return result;
}

MongoResult MongoClientImpl::doUpdate(mongoc_client_t *client,
                                      const std::string &db,
                                      const std::string &collection,
                                      const JsonValue &filter,
                                      const JsonValue &update,
                                      bool upsert,
                                      bool many)
{
    requireDbColl(db, collection);
    auto filterDoc = jsonToBson(filter, "filter");
    auto updateDoc = jsonToBson(update, "update");
    auto opts = makeUpsertOpts(upsert);
    auto coll = getCollection(client, db, collection);
    StackBson reply;
    bson_error_t error{};
    bool ok = many
                  ? mongoc_collection_update_many(
                        coll.get(), filterDoc.get(), updateDoc.get(),
                        opts.get(), reply.get(), &error)
                  : mongoc_collection_update_one(
                        coll.get(), filterDoc.get(), updateDoc.get(),
                        opts.get(), reply.get(), &error);
    if (!ok)
    {
        throw makeException(error, many ? "updateMany" : "updateOne");
    }
    MongoResult result;
    result.setMatchedCount(replyCount(reply.get(), "matchedCount"));
    result.setModifiedCount(replyCount(reply.get(), "modifiedCount"));
    auto upsertedId = idToString(reply.get(), "upsertedId");
    if (!upsertedId.empty())
    {
        result.setUpsertedId(std::move(upsertedId));
    }
    return result;
}

MongoResult MongoClientImpl::doDelete(mongoc_client_t *client,
                                      const std::string &db,
                                      const std::string &collection,
                                      const JsonValue &filter,
                                      bool many)
{
    requireDbColl(db, collection);
    auto filterDoc = jsonToBson(filter, "filter");
    auto coll = getCollection(client, db, collection);
    StackBson reply;
    bson_error_t error{};
    bool ok = many ? mongoc_collection_delete_many(coll.get(),
                                                    filterDoc.get(),
                                                    nullptr, reply.get(),
                                                    &error)
                   : mongoc_collection_delete_one(coll.get(),
                                                  filterDoc.get(), nullptr,
                                                  reply.get(), &error);
    if (!ok)
    {
        throw makeException(error, many ? "deleteMany" : "deleteOne");
    }
    MongoResult result;
    result.setDeletedCount(replyCount(reply.get(), "deletedCount"));
    return result;
}
}
}
