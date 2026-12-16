#include "Date.h"
#include "Funcs.h"
#include <cstdlib>
#include <limits>
#include <iostream>
#include <string.h>
#ifdef _WIN32
#include <winsock2.h>
#include <time.h>
#else
#include <sys/time.h>
#endif

namespace ultrantor
{
#ifdef _WIN32
int gettimeofday(timeval *tp, void *tzp)
{
    time_t clock;
    struct tm tm;
    SYSTEMTIME wtm;

    GetLocalTime(&wtm);
    tm.tm_year = wtm.wYear - 1900;
    tm.tm_mon = wtm.wMonth - 1;
    tm.tm_mday = wtm.wDay;
    tm.tm_hour = wtm.wHour;
    tm.tm_min = wtm.wMinute;
    tm.tm_sec = wtm.wSecond;
    tm.tm_isdst = -1;
    clock = mktime(&tm);
    tp->tv_sec = static_cast<long>(clock);
    tp->tv_usec = wtm.wMilliseconds * 1000;

    return (0);
}
#endif
#ifdef _WIN32
#elif defined(__linux__) || defined(__APPLE__) || defined(__FreeBSD__) || \
    defined(__OpenBSD__) || defined(__NetBSD__) || defined(__DragonFly__)
#define ULTRANTOR_HAS_TM_GMTOFF 1
#endif

namespace
{
inline bool localTimeOf(time_t seconds, struct tm &out)
{
    memset(&out, 0, sizeof(out));
#ifdef _WIN32
    return localtime_s(&out, &seconds) == 0;
#else
    return localtime_r(&seconds, &out) != nullptr;
#endif
}

inline bool utcTimeOf(time_t seconds, struct tm &out)
{
    memset(&out, 0, sizeof(out));
#ifdef _WIN32
    return gmtime_s(&out, &seconds) == 0;
#else
    return gmtime_r(&seconds, &out) != nullptr;
#endif
}
inline time_t timeGm(struct tm &tm)
{
#ifdef _WIN32
    return _mkgmtime(&tm);
#else
    return timegm(&tm);
#endif
}
int64_t utcOffsetAt(time_t seconds)
{
    struct tm localTm;
    if (!localTimeOf(seconds, localTm))
    {
        seconds = 0;
        if (!localTimeOf(seconds, localTm))
            return 0;
    }
#ifdef ULTRANTOR_HAS_TM_GMTOFF
    return static_cast<int64_t>(localTm.tm_gmtoff);
#else
    struct tm asUtc = localTm;
    const time_t reinterpreted = timeGm(asUtc);
    if (reinterpreted == static_cast<time_t>(-1))
        return 0;
    return static_cast<int64_t>(reinterpreted) - static_cast<int64_t>(seconds);
#endif
}

struct DateFields
{
    unsigned int year;
    unsigned int month;
    unsigned int day;
    unsigned int hour;
    unsigned int minute;
    unsigned int second;
    unsigned int microSecond;
};
Date dateFromFields(const DateFields &f, int64_t utcOffsetSeconds)
{
    struct tm tm;
    memset(&tm, 0, sizeof(tm));
    tm.tm_year = static_cast<int>(f.year) - 1900;
    tm.tm_mon = static_cast<int>(f.month) - 1;
    tm.tm_mday = static_cast<int>(f.day);
    tm.tm_hour = static_cast<int>(f.hour);
    tm.tm_min = static_cast<int>(f.minute);
    tm.tm_sec = static_cast<int>(f.second);
    tm.tm_isdst = 0;
    const time_t epoch = timeGm(tm);
    return Date((static_cast<int64_t>(epoch) - utcOffsetSeconds) *
                    Date::MICRO_SECONDS_PER_SEC +
                f.microSecond);
}
}

const Date Date::date()
{
#ifdef _WIN32
    timeval tv;
    gettimeofday(&tv, NULL);
    int64_t seconds = tv.tv_sec;
    return Date(seconds * MICRO_SECONDS_PER_SEC + tv.tv_usec);
#else
    struct timeval tv;
    gettimeofday(&tv, NULL);
    int64_t seconds = tv.tv_sec;
    return Date(seconds * MICRO_SECONDS_PER_SEC + tv.tv_usec);
#endif
}

int64_t Date::timezoneOffset(int64_t secondsSinceEpoch)
{
    return utcOffsetAt(static_cast<time_t>(secondsSinceEpoch));
}

int64_t Date::timezoneOffset()
{
    return timezoneOffset(Date::date().secondsSinceEpoch());
}

const Date Date::after(double second) const
{
    return Date(static_cast<int64_t>(microSecondsSinceEpoch_ +
                                     second * MICRO_SECONDS_PER_SEC));
}
const Date Date::roundSecond() const
{
    return Date(microSecondsSinceEpoch_ -
                (microSecondsSinceEpoch_ % MICRO_SECONDS_PER_SEC));
}
const Date Date::roundDay() const
{
    struct tm t;
    time_t seconds =
        static_cast<time_t>(microSecondsSinceEpoch_ / MICRO_SECONDS_PER_SEC);
#ifdef _WIN32
    localtime_s(&t, &seconds);
#else
    localtime_r(&seconds, &t);
#endif
    t.tm_hour = 0;
    t.tm_min = 0;
    t.tm_sec = 0;
    return Date(mktime(&t) * MICRO_SECONDS_PER_SEC);
}
struct tm Date::tmStruct() const
{
    time_t seconds =
        static_cast<time_t>(microSecondsSinceEpoch_ / MICRO_SECONDS_PER_SEC);
    struct tm tm_time;
#ifdef _WIN32
    gmtime_s(&tm_time, &seconds);
#else
    gmtime_r(&seconds, &tm_time);
#endif
    return tm_time;
}
std::string Date::toFormattedString(bool showMicroseconds) const
{
    const int64_t epochSeconds =
        microSecondsSinceEpoch_ / MICRO_SECONDS_PER_SEC;
    if (!showMicroseconds)
    {
        static thread_local int64_t cachedSeconds =
            (std::numeric_limits<int64_t>::min)();
        static thread_local char cachedBuf[32] = {0};
        if (cachedSeconds == epochSeconds)
        {
            return std::string(cachedBuf);
        }
        char buf[128] = {0};
        time_t seconds = static_cast<time_t>(epochSeconds);
        struct tm tm_time;
#ifdef _WIN32
        gmtime_s(&tm_time, &seconds);
#else
        gmtime_r(&seconds, &tm_time);
#endif
        snprintf(buf,
                 sizeof(buf),
                 "%4d%02d%02d %02d:%02d:%02d",
                 tm_time.tm_year + 1900,
                 tm_time.tm_mon + 1,
                 tm_time.tm_mday,
                 tm_time.tm_hour,
                 tm_time.tm_min,
                 tm_time.tm_sec);
        memcpy(cachedBuf, buf, sizeof(cachedBuf));
        cachedSeconds = epochSeconds;
        return std::string(buf);
    }
    char buf[128] = {0};
    time_t seconds = static_cast<time_t>(epochSeconds);
    struct tm tm_time;
#ifdef _WIN32
    gmtime_s(&tm_time, &seconds);
#else
    gmtime_r(&seconds, &tm_time);
#endif

    if (showMicroseconds)
    {
        int microseconds =
            static_cast<int>(microSecondsSinceEpoch_ % MICRO_SECONDS_PER_SEC);
        snprintf(buf,
                 sizeof(buf),
                 "%4d%02d%02d %02d:%02d:%02d.%06d",
                 tm_time.tm_year + 1900,
                 tm_time.tm_mon + 1,
                 tm_time.tm_mday,
                 tm_time.tm_hour,
                 tm_time.tm_min,
                 tm_time.tm_sec,
                 microseconds);
    }
    else
    {
        snprintf(buf,
                 sizeof(buf),
                 "%4d%02d%02d %02d:%02d:%02d",
                 tm_time.tm_year + 1900,
                 tm_time.tm_mon + 1,
                 tm_time.tm_mday,
                 tm_time.tm_hour,
                 tm_time.tm_min,
                 tm_time.tm_sec);
    }
    return buf;
}
std::string Date::toCustomFormattedString(const std::string &fmtStr,
                                          bool showMicroseconds) const
{
    if (!showMicroseconds)
    {
        static thread_local int64_t cachedSeconds =
            (std::numeric_limits<int64_t>::min)();
        static thread_local std::string cachedFmt;
        static thread_local char cachedBuf[256] = {0};
        const int64_t epochSeconds =
            microSecondsSinceEpoch_ / MICRO_SECONDS_PER_SEC;
        if (cachedSeconds == epochSeconds && cachedFmt == fmtStr)
        {
            return std::string(cachedBuf);
        }
        char buf[256] = {0};
        time_t seconds = static_cast<time_t>(epochSeconds);
        struct tm tm_time;
#ifdef _WIN32
        gmtime_s(&tm_time, &seconds);
#else
        gmtime_r(&seconds, &tm_time);
#endif
        strftime(buf, sizeof(buf), fmtStr.c_str(), &tm_time);
        memcpy(cachedBuf, buf, sizeof(cachedBuf));
        cachedFmt = fmtStr;
        cachedSeconds = epochSeconds;
        return std::string(buf);
    }
    char buf[256] = {0};
    time_t seconds =
        static_cast<time_t>(microSecondsSinceEpoch_ / MICRO_SECONDS_PER_SEC);
    struct tm tm_time;
#ifdef _WIN32
    gmtime_s(&tm_time, &seconds);
#else
    gmtime_r(&seconds, &tm_time);
#endif
    strftime(buf, sizeof(buf), fmtStr.c_str(), &tm_time);
    if (!showMicroseconds)
        return std::string(buf);
    char decimals[12] = {0};
    int microseconds =
        static_cast<int>(microSecondsSinceEpoch_ % MICRO_SECONDS_PER_SEC);
    snprintf(decimals, sizeof(decimals), ".%06d", microseconds);
    std::string result(buf);
    result.append(decimals);
    return result;
}
void Date::toCustomFormattedString(const std::string &fmtStr,
                                   char *str,
                                   size_t len) const
{
    time_t seconds =
        static_cast<time_t>(microSecondsSinceEpoch_ / MICRO_SECONDS_PER_SEC);
    struct tm tm_time;
#ifdef _WIN32
    gmtime_s(&tm_time, &seconds);
#else
    gmtime_r(&seconds, &tm_time);
#endif
    strftime(str, len, fmtStr.c_str(), &tm_time);
}
std::string Date::toFormattedStringLocal(bool showMicroseconds) const
{
    const int64_t epochSeconds =
        microSecondsSinceEpoch_ / MICRO_SECONDS_PER_SEC;
    if (!showMicroseconds)
    {
        static thread_local int64_t cachedSeconds =
            (std::numeric_limits<int64_t>::min)();
        static thread_local char cachedBuf[32] = {0};
        if (cachedSeconds == epochSeconds)
        {
            return std::string(cachedBuf);
        }
        char buf[128] = {0};
        time_t seconds = static_cast<time_t>(epochSeconds);
        struct tm tm_time;
#ifdef _WIN32
        localtime_s(&tm_time, &seconds);
#else
        localtime_r(&seconds, &tm_time);
#endif
        snprintf(buf,
                 sizeof(buf),
                 "%4d%02d%02d %02d:%02d:%02d",
                 tm_time.tm_year + 1900,
                 tm_time.tm_mon + 1,
                 tm_time.tm_mday,
                 tm_time.tm_hour,
                 tm_time.tm_min,
                 tm_time.tm_sec);
        memcpy(cachedBuf, buf, sizeof(cachedBuf));
        cachedSeconds = epochSeconds;
        return std::string(buf);
    }
    char buf[128] = {0};
    time_t seconds = static_cast<time_t>(epochSeconds);
    struct tm tm_time;
#ifdef _WIN32
    localtime_s(&tm_time, &seconds);
#else
    localtime_r(&seconds, &tm_time);
#endif

    if (showMicroseconds)
    {
        int microseconds =
            static_cast<int>(microSecondsSinceEpoch_ % MICRO_SECONDS_PER_SEC);
        snprintf(buf,
                 sizeof(buf),
                 "%4d%02d%02d %02d:%02d:%02d.%06d",
                 tm_time.tm_year + 1900,
                 tm_time.tm_mon + 1,
                 tm_time.tm_mday,
                 tm_time.tm_hour,
                 tm_time.tm_min,
                 tm_time.tm_sec,
                 microseconds);
    }
    else
    {
        snprintf(buf,
                 sizeof(buf),
                 "%4d%02d%02d %02d:%02d:%02d",
                 tm_time.tm_year + 1900,
                 tm_time.tm_mon + 1,
                 tm_time.tm_mday,
                 tm_time.tm_hour,
                 tm_time.tm_min,
                 tm_time.tm_sec);
    }
    return buf;
}
namespace
{
std::string formatDbString(const struct tm &tm_time,
                           int64_t microSeconds,
                           bool dateOnly)
{
    char buf[128] = {0};
    if (microSeconds != 0)
    {
        snprintf(buf,
                 sizeof(buf),
                 "%4d-%02d-%02d %02d:%02d:%02d.%06d",
                 tm_time.tm_year + 1900,
                 tm_time.tm_mon + 1,
                 tm_time.tm_mday,
                 tm_time.tm_hour,
                 tm_time.tm_min,
                 tm_time.tm_sec,
                 static_cast<int>(microSeconds));
    }
    else if (dateOnly)
    {
        snprintf(buf,
                 sizeof(buf),
                 "%4d-%02d-%02d",
                 tm_time.tm_year + 1900,
                 tm_time.tm_mon + 1,
                 tm_time.tm_mday);
    }
    else
    {
        snprintf(buf,
                 sizeof(buf),
                 "%4d-%02d-%02d %02d:%02d:%02d",
                 tm_time.tm_year + 1900,
                 tm_time.tm_mon + 1,
                 tm_time.tm_mday,
                 tm_time.tm_hour,
                 tm_time.tm_min,
                 tm_time.tm_sec);
    }
    return buf;
}
}

std::string Date::toDbStringLocal() const
{
    time_t seconds =
        static_cast<time_t>(microSecondsSinceEpoch_ / MICRO_SECONDS_PER_SEC);
    struct tm tm_time;
    localTimeOf(seconds, tm_time);
    return formatDbString(tm_time,
                          microSecondsSinceEpoch_ % MICRO_SECONDS_PER_SEC,
                          *this == roundDay());
}
std::string Date::toDbString() const
{
    time_t seconds =
        static_cast<time_t>(microSecondsSinceEpoch_ / MICRO_SECONDS_PER_SEC);
    struct tm tm_time;
    utcTimeOf(seconds, tm_time);
    const bool dateOnly =
        (tm_time.tm_hour == 0 && tm_time.tm_min == 0 && tm_time.tm_sec == 0);
    return formatDbString(tm_time,
                          microSecondsSinceEpoch_ % MICRO_SECONDS_PER_SEC,
                          dateOnly);
}

static std::string remove_timezone_suffix(const std::string &second)
{
    return second.substr(0, second.find_first_of("+-"));
}
static DateFields parseDbString(const std::string &datetime)
{
    DateFields f{};
    std::vector<std::string> &&v = splitString(datetime, " ");

    if (v.size() == 0)
    {
        throw std::invalid_argument("Invalid date string: " + datetime);
    }
    const std::vector<std::string> date = splitString(v[0], "-");
    if (date.size() != 3)
    {
        throw std::invalid_argument("Invalid date string: " + datetime);
    }
    if (v.size() == 1)
    {
        try
        {
            f.year = std::stol(date[0]);
            f.month = std::stol(date[1]);
            f.day = std::stol(date[2]);
        }
        catch (...)
        {
            throw std::invalid_argument("Invalid date string: " + datetime);
        }
        return f;
    }

    if (v.size() == 2)
    {
        try
        {
            f.year = std::stol(date[0]);
            f.month = std::stol(date[1]);
            f.day = std::stol(date[2]);
            std::vector<std::string> time = splitString(v[1], ":");
            if (2 < time.size())
            {
                f.hour = std::stol(time[0]);
                f.minute = std::stol(time[1]);
                auto seconds = splitString(time[2], ".");
                if (seconds.empty())
                {
                    // splitString drops empty tokens, so a trailing
                    // "." (e.g. "08:23:.") yields an empty vector and
                    // seconds[0] was an out-of-bounds read. The
                    // surrounding catch() converts this into the
                    // documented invalid_argument.
                    throw std::invalid_argument(
                        "Invalid date string: " + datetime);
                }
                f.second = std::stol(seconds[0]);
                if (1 < seconds.size())
                {
                    auto second = remove_timezone_suffix(seconds[1]);

                    if (second.length() > 6)
                    {
                        second.resize(6);
                    }
                    else if (second.length() < 6)
                    {
                        second.append(6 - second.length(), '0');
                    }
                    f.microSecond = std::stol(second);
                }
            }
        }
        catch (...)
        {
            throw std::invalid_argument("Invalid date string: " + datetime);
        }
        return f;
    }

    throw std::invalid_argument("Invalid date string: " + datetime);
}

Date Date::fromDbStringLocal(const std::string &datetime)
{
    const DateFields f = parseDbString(datetime);
    return Date(
        f.year, f.month, f.day, f.hour, f.minute, f.second, f.microSecond);
}

Date Date::fromDbString(const std::string &datetime)
{
    return dateFromFields(parseDbString(datetime), 0);
}

static int parseTzOffset(std::string &tz, int tzSign)
{
    if (tz.empty())
    {
        return 0;
    }
    if (tzSign == 0)
    {
        if (tz[0] == '-' || tz[0] == '+')
        {
            tzSign = tz[0] == '-' ? -1 : 1;
            tz = tz.substr(1);
        }
        else
        {
            tzSign = 1;
        }
    }

    if (tz == "Z")
    {
        return 0;
    }

    auto tzParts = splitString(tz, ":");
    if (tzParts.size() == 1 && tz.size() >= 4)
    {
        tzParts = {tz.substr(0, 2), tz.substr(2)};
    }

    int tzHour = tzParts.size() > 0 ? std::stoi(tzParts[0]) : 0;
    int tzMin = tzParts.size() > 1 ? std::stoi(tzParts[1]) : 0;
    return tzSign * (tzHour * 3600 + tzMin * 60);
}
static std::vector<std::string> splitString2(const std::string &s,
                                             const std::string &delimiters,
                                             bool acceptEmptyString = false)
{
    if (delimiters.empty())
        return std::vector<std::string>{};
    std::vector<std::string> v;
    size_t last = 0;
    size_t next = 0;
    while ((next = s.find_first_of(delimiters, last)) != std::string::npos)
    {
        if (next > last || acceptEmptyString)
            v.push_back(s.substr(last, next - last));
        last = next + 1;
    }
    if (s.length() > last || acceptEmptyString)
        v.push_back(s.substr(last));
    return v;
}

Date Date::fromISOString(const std::string &datetime)
{
    unsigned int year = {0}, month = {0}, day = {0}, hour = {0}, minute = {0},
                 second = {0}, microSecond = {0};
    int tzSign{0}, tzOffset{0};
    std::vector<std::string> v = splitString2(datetime, "T ");
    if (v.empty())
    {
        throw std::invalid_argument("Invalid date string: " + datetime);
    }
    const std::vector<std::string> date = splitString(v[0], "-");
    if (date.size() != 3)
    {
        throw std::invalid_argument("Invalid date string: " + datetime);
    }
    year = std::stol(date[0]);
    month = std::stol(date[1]);
    day = std::stol(date[2]);
    if (v.size() <= 1)
    {
        return ultrantor::Date{year, month, day};
    }
    if (v.size() == 2)
    {
        auto pos = v[1].find('+');
        if (pos != std::string::npos)
        {
            tzSign = 1;
            v.push_back(v[1].substr(pos + 1));
            v[1] = v[1].substr(0, pos);
        }
        else if ((pos = v[1].find('-')) != std::string::npos)
        {
            tzSign = -1;
            v.push_back(v[1].substr(pos + 1));
            v[1] = v[1].substr(0, pos);
        }
        else if (!v[1].empty() && v[1].back() == 'Z')
        {
            v[1].pop_back();
            tzSign = 1;
            v.emplace_back("Z");
        }
    }
    std::vector<std::string> timeParts = splitString(v[1], ":");
    if (timeParts.size() < 2 || timeParts.size() > 3)
    {
        throw std::invalid_argument("Invalid time string: " + datetime);
    }
    hour = std::stol(timeParts[0]);
    minute = std::stol(timeParts[1]);
    if (timeParts.size() == 3)
    {
        auto secParts = splitString(timeParts[2], ".");
        if (secParts.empty())
        {
            // Same empty-vector hazard as parseDbString: indexing
            // secParts[0] for input like "HH:MM:." was an
            // out-of-bounds read before std::stol ever ran.
            throw std::invalid_argument("Invalid time string: " + datetime);
        }
        second = std::stol(secParts[0]);
        if (secParts.size() > 1)
        {
            if (secParts[1].length() > 6)
            {
                secParts[1].resize(6);
            }
            else if (secParts[1].length() < 6)
            {
                secParts[1].append(6 - secParts[1].length(), '0');
            }
            microSecond = std::stol(secParts[1]);
        }
    }
    if (v.size() >= 3)
    {
        tzOffset = parseTzOffset(v[2], tzSign);
        const DateFields fields{
            year, month, day, hour, minute, second, microSecond};
        return dateFromFields(fields, tzOffset);
    }
    return ultrantor::Date(year, month, day, hour, minute, second, microSecond);
}

std::string Date::toCustomFormattedStringLocal(const std::string &fmtStr,
                                               bool showMicroseconds) const
{
    char buf[256] = {0};
    time_t seconds =
        static_cast<time_t>(microSecondsSinceEpoch_ / MICRO_SECONDS_PER_SEC);
    struct tm tm_time;
#ifdef _WIN32
    localtime_s(&tm_time, &seconds);
#else
    localtime_r(&seconds, &tm_time);
#endif
    strftime(buf, sizeof(buf), fmtStr.c_str(), &tm_time);
    if (!showMicroseconds)
        return std::string(buf);
    char decimals[12] = {0};
    int microseconds =
        static_cast<int>(microSecondsSinceEpoch_ % MICRO_SECONDS_PER_SEC);
    snprintf(decimals, sizeof(decimals), ".%06d", microseconds);
    std::string result(buf);
    result.append(decimals);
    return result;
}
Date::Date(unsigned int year,
           unsigned int month,
           unsigned int day,
           unsigned int hour,
           unsigned int minute,
           unsigned int second,
           unsigned int microSecond)
{
    struct tm tm;
    memset(&tm, 0, sizeof(tm));
    tm.tm_isdst = -1;
    time_t epoch;
    tm.tm_year = year - 1900;
    tm.tm_mon = month - 1;
    tm.tm_mday = day;
    tm.tm_hour = hour;
    tm.tm_min = minute;
    tm.tm_sec = second;
    epoch = mktime(&tm);
    microSecondsSinceEpoch_ =
        static_cast<int64_t>(epoch) * MICRO_SECONDS_PER_SEC + microSecond;
}

}
