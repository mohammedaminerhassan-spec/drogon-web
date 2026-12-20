#include "HttpUtils.h"
#include <drogon/drogon.h>
#include <drogon/plugins/AccessLogger.h>
#include <drogon/plugins/RealIpResolver.h>
#include <drogon/utils/JsonSerialize.h>
#include <regex>
#include <thread>
#include <array>
#include <charconv>
#include <cstring>
#if !defined _WIN32 && !defined __HAIKU__
#include <unistd.h>
#include <sys/syscall.h>
#elif defined __HAIKU__
#include <unistd.h>
#else
#include <sstream>
#endif
#ifdef __FreeBSD__
#include <pthread_np.h>
#endif

#ifdef DROGON_SPDLOG_SUPPORT
#include <spdlog/spdlog.h>
#include <spdlog/logger.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/sinks/rotating_file_sink.h>
#ifdef _WIN32
#include <spdlog/sinks/msvc_sink.h>
#undef min
#undef max
#endif
#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#define os_access access
#elif !defined(_WIN32) || defined(__MINGW32__)
#include <sys/file.h>
#include <unistd.h>
#define os_access access
#else
#include <io.h>
#define os_access _waccess
#define R_OK 04
#define W_OK 02
#endif
#endif

using namespace drogon;
using namespace drogon::plugin;

namespace
{
thread_local ultrantor::Date logNowStorage;
thread_local bool logNowValidStorage{false};
ultrantor::Date currentLogNow()
{
    return logNowValidStorage ? logNowStorage : ultrantor::Date::now();
}
std::string_view formatIpPort(const ultrantor::InetAddress &addr,
                              char *buf,
                              std::size_t cap)
{
    char *p = buf;
    char *const end = buf + cap;
    const auto appendByte = [&](char ch) {
        if (p < end)
            *p++ = ch;
    };
    const auto appendText = [&](std::string_view text) {
        for (const char ch : text)
            appendByte(ch);
    };
    const auto appendUnsigned = [&](unsigned value) {
        char tmp[16];
        const auto res = std::to_chars(tmp, tmp + sizeof(tmp), value);
        appendText(std::string_view(tmp, static_cast<std::size_t>(res.ptr - tmp)));
    };
    if (addr.isIpV6())
    {
#ifdef _WIN32
        const char *text = ::inet_ntop(AF_INET6,
                                       (PVOID)addr.ip6NetEndian(),
                                       p,
                                       static_cast<int>(end - p));
#else
        const char *text = ::inet_ntop(AF_INET6,
                                       addr.ip6NetEndian(),
                                       p,
                                       static_cast<socklen_t>(end - p));
#endif
        if (text != nullptr)
            p += std::strlen(p);
        if (p > end)
            p = end;
    }
    else
    {
        const uint32_t net = addr.ipNetEndian();
        unsigned char octets[4];
        std::memcpy(octets, &net, sizeof(octets));
        for (int i = 0; i < 4; ++i)
        {
            if (i > 0)
                appendByte('.');
            appendUnsigned(octets[i]);
        }
    }
    appendByte(':');
    appendUnsigned(addr.toPort());
    return std::string_view(buf, static_cast<std::size_t>(p - buf));
}
bool isLiteralExemptPattern(std::string_view pattern)
{
    return pattern.find_first_of(".^$|()[]{}\\*+?") ==
           std::string_view::npos;
}
}

bool AccessLogger::useRealIp_ = false;

void AccessLogger::initAndStart(const JsonValue &config)
{
    // Typed config readers: validate the member's type before as*()
    // so a wrong-typed value logs an error and falls back to the
    // default instead of throwing out of plugin startup.
    const auto readBool = [&config](const char *key, bool fallback) {
        const JsonValue *value = config.find(key);
        if (value == nullptr)
            return fallback;
        if (!value->isBool())
        {
            LOG_ERROR << "AccessLogger: '" << key
                      << "' must be a boolean; using default";
            return fallback;
        }
        return value->asBool();
    };
    const auto readString = [&config](const char *key,
                                      const std::string &fallback) {
        const JsonValue *value = config.find(key);
        if (value == nullptr)
            return fallback;
        if (!value->isString())
        {
            LOG_ERROR << "AccessLogger: '" << key
                      << "' must be a string; using default";
            return fallback;
        }
        return value->asString();
    };
    const auto readInt = [&config](const char *key, int fallback) {
        const JsonValue *value = config.find(key);
        if (value == nullptr)
            return fallback;
        if (!value->isNumeric())
        {
            LOG_ERROR << "AccessLogger: '" << key
                      << "' must be a number; using default";
            return fallback;
        }
        return value->asInt();
    };
    const auto readUInt64 = [&config](const char *key,
                                      uint64_t fallback) {
        const JsonValue *value = config.find(key);
        if (value == nullptr)
            return fallback;
        if (!value->isNumeric())
        {
            LOG_ERROR << "AccessLogger: '" << key
                      << "' must be a number; using default";
            return fallback;
        }
        return value->asUInt64();
    };
    useLocalTime_ = readBool("use_local_time", true);
    showMicroseconds_ = readBool("show_microseconds", true);
    timeFormat_ = readString("custom_time_format", "");
    useCustomTimeFormat_ = !timeFormat_.empty();
    useRealIp_ = readBool("use_real_ip", false);

    logFunctionMap_ = {{"$request_path", outputReqPath},
                       {"$path", outputReqPath},
                       {"$date",
                        [this](ultrantor::LogStream &stream,
                               const drogon::HttpRequestPtr &req,
                               const drogon::HttpResponsePtr &resp) {
                            outputDate(stream, req, resp);
                        }},
                       {"$request_date",
                        [this](ultrantor::LogStream &stream,
                               const drogon::HttpRequestPtr &req,
                               const drogon::HttpResponsePtr &resp) {
                            outputReqDate(stream, req, resp);
                        }},
                       {"$request_query", outputReqQuery},
                       {"$request_url", outputReqURL},
                       {"$query", outputReqQuery},
                       {"$url", outputReqURL},
                       {"$request_version", outputVersion},
                       {"$version", outputVersion},
                       {"$request", outputReqLine},
                       {"$remote_addr", outputRemoteAddr},
                       {"$local_addr", outputLocalAddr},
                       {"$request_len", outputReqLength},
                       {"$body_bytes_received", outputReqLength},
                       {"$method", outputMethod},
                       {"$thread", outputThreadNumber},
                       {"$response_len", outputRespLength},
                       {"$body_bytes_sent", outputRespLength},
                       {"$status", outputStatusString},
                       {"$status_code", outputStatusCode},
                       {"$processing_time", outputProcessingTime},
                       {"$upstream_http_content-type", outputRespContentType},
                       {"$upstream_http_content_type", outputRespContentType}};
    auto format = readString("log_format", "");
    jsonAuditMode_ = format == "json";
    if (!jsonAuditMode_)
    {
        if (format.empty())
        {
            format =
                "$request_date $method $url [$body_bytes_received] "
                "($remote_addr - "
                "$local_addr) $status $body_bytes_sent $processing_time";
        }
        createLogFunctions(format);
    }
    auto logPath = readString("log_path", "");

    if (config.isMember("path_exempt"))
    {
        const auto addPattern = [this](const std::string &pattern,
                                       std::vector<std::string> &regexParts) {
            if (isLiteralExemptPattern(pattern))
                exemptExact_.push_back(pattern);
            else
                regexParts.push_back(pattern);
        };
        std::vector<std::string> regexParts;
        if (config["path_exempt"].isArray())
        {
            const auto &exempts = config["path_exempt"];
            for (const auto &exempt : exempts)
            {
                if (!exempt.isString())
                {
                    LOG_ERROR << "path_exempt entries must be strings!";
                    continue;
                }
                addPattern(exempt.asString(), regexParts);
            }
        }
        else if (config["path_exempt"].isString())
        {
            addPattern(config["path_exempt"].asString(), regexParts);
        }
        else
        {
            LOG_ERROR << "path_exempt must be a string or string array!";
        }
        if (!regexParts.empty())
        {
            std::string regexString;
            for (size_t i = 0; i < regexParts.size(); ++i)
            {
                if (i > 0)
                    regexString.append("|");
                regexString.append("(").append(regexParts[i]).append(")");
            }
            exemptRegex_ = std::regex(regexString);
            regexFlag_ = true;
        }
    }

#ifdef DROGON_SPDLOG_SUPPORT
    auto logWithSpdlog = ultrantor::Logger::hasSpdLogSupport() &&
                         readBool("use_spdlog", false);
    if (logWithSpdlog)
    {
        logIndex_ = readInt("log_index", 0);
        if (!ultrantor::Logger::getSpdLogger(logIndex_))
        {
            ultrantor::Logger::enableSpdLog(logIndex_);
            auto logger = ultrantor::Logger::getSpdLogger(logIndex_);
            std::vector<spdlog::sink_ptr> sinks;
            while (!logPath.empty())
            {
                auto fsLogPath =
                    std::filesystem::path(utils::toNativePath(logPath));
                std::error_code fsErr;
                if (!std::filesystem::create_directories(fsLogPath, fsErr) &&
                    fsErr)
                {
                    LOG_ERROR << "could not create log file path";
                    break;
                }
                if (os_access(fsLogPath.native().c_str(), W_OK) != 0)
                {
                    LOG_ERROR << "cannot create files in log folder";
                    break;
                }
                std::filesystem::path fileName(
                    readString("log_file", "access.log"));
                if (fileName.empty())
                    fileName = "access.log";
                else
                    fileName.replace_extension(".log");
                auto sizeLimit = readUInt64("log_size_limit", 0);
                if (sizeLimit == 0)
                    sizeLimit = readUInt64("size_limit", 0);
                if (sizeLimit == 0)
                    sizeLimit = std::numeric_limits<std::size_t>::max();
                std::size_t maxFiles =
                    static_cast<std::size_t>(readUInt64("max_files", 0));
                sinks.push_back(
                    std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
                        (fsLogPath / fileName).string(),
                        sizeLimit,
                        std::min(maxFiles, std::size_t(20000)),
                        false));
                break;
            }
            if (sinks.empty())
                sinks.push_back(
                    std::make_shared<spdlog::sinks::stderr_color_sink_mt>());
#if defined(_WIN32) && defined(_DEBUG)
            sinks.push_back(std::make_shared<spdlog::sinks::msvc_sink_mt>());
#endif
            logger->sinks() = sinks;
            logger->set_pattern("%v");
        }
    }
    else
#endif
        if (!logPath.empty())
    {
        auto fileName = readString("log_file", "access.log");
        auto extension = std::string(".log");
        auto pos = fileName.rfind('.');
        if (pos != std::string::npos)
        {
            extension = fileName.substr(pos);
            fileName = fileName.substr(0, pos);
        }
        if (fileName.empty())
        {
            fileName = "access";
        }
        asyncFileLogger_.setFileName(fileName, extension, logPath);
        asyncFileLogger_.startLogging();
        logIndex_ = readInt("log_index", 0);
        ultrantor::Logger::setOutputFunction(
            [&](const char *msg, const uint64_t len) {
                asyncFileLogger_.output(msg, len);
            },
            [&]() { asyncFileLogger_.flush(); },
            logIndex_);
        auto sizeLimit = readUInt64("log_size_limit", 0);
        if (sizeLimit == 0)
        {
            sizeLimit = readUInt64("size_limit", 0);
        }
        if (sizeLimit > 0)
        {
            asyncFileLogger_.setFileSizeLimit(sizeLimit);
        }
        auto maxFiles = static_cast<std::size_t>(readUInt64("max_files", 0));
        asyncFileLogger_.setMaxFiles(maxFiles);
    }
    drogon::app().registerPreSendingAdvice(
        [this](const drogon::HttpRequestPtr &req,
               const drogon::HttpResponsePtr &resp) {
            const auto &path = req->path();
            for (const auto &exact : exemptExact_)
            {
                if (path == exact)
                    return;
            }
            if (regexFlag_ && std::regex_match(path, exemptRegex_))
                return;
            logging(LOG_RAW_TO(logIndex_), req, resp);
        });
}

void AccessLogger::shutdown()
{
}

void AccessLogger::logging(ultrantor::LogStream &stream,
                           const drogon::HttpRequestPtr &req,
                           const drogon::HttpResponsePtr &resp)
{
    const auto savedNow = logNowStorage;
    const auto savedValid = logNowValidStorage;
    logNowStorage = ultrantor::Date::now();
    logNowValidStorage = true;
    const auto restoreNow = [&]() {
        logNowStorage = savedNow;
        logNowValidStorage = savedValid;
    };
    if (jsonAuditMode_)
    {
        thread_local std::string auditBuf;
        auditBuf.clear();
        const auto start = req->creationDate();
        const auto &end = logNowStorage;
        bool first = true;
        const auto appendKey = [&](const char *key) {
            if (!first)
                auditBuf.push_back(',');
            first = false;
            auditBuf.push_back('"');
            auditBuf.append(key);
            auditBuf.append("\":");
        };
        const auto appendStringField = [&](const char *key,
                                           std::string_view value) {
            appendKey(key);
            drogon::detail::appendJsonString(auditBuf, value, false);
        };
        const auto appendIntField = [&](const char *key, int64_t value) {
            appendKey(key);
            drogon::detail::appendJsonInteger(auditBuf, value);
        };
        auditBuf.push_back('{');
        appendKey("latency_ms");
        drogon::detail::appendJsonNumber(
            auditBuf,
            static_cast<double>(end.microSecondsSinceEpoch() -
                                start.microSecondsSinceEpoch()) /
                1000.0,
            17,
            false);
        appendStringField(
            "method",
            req->methodString() != nullptr
                ? std::string_view(req->methodString())
                : std::string_view{});
        appendStringField("path", req->path());
        {
            char ipBuf[64];
            const auto ipPort = formatIpPort(
                useRealIp_ ? RealIpResolver::GetRealAddr(req)
                           : req->peerAddr(),
                ipBuf,
                sizeof(ipBuf));
            appendStringField("remote_addr", ipPort);
        }
        appendIntField("response_bytes",
                       static_cast<int64_t>(resp->getBody().size()));
        appendIntField("status", static_cast<int64_t>(resp->statusCode()));
        if (auto attrs = req->attributes())
        {
            if (attrs->find("drogon.jwt.claims"))
            {
                const auto claims =
                    attrs->get<JsonValue>("drogon.jwt.claims");
                const JsonValue *sub =
                    claims.isObject() ? claims.find("sub") : nullptr;
                if (sub != nullptr && sub->isString())
                    appendStringField("subject", sub->asStringView());
            }
        }
        {
            drogon::utils::TraceContext parsedContext;
            const drogon::utils::TraceContext *traceContext = nullptr;
            if (const auto *current = drogon::utils::getCurrentTraceContext();
                current != nullptr && current->isValid())
            {
                traceContext = current;
            }
            else if (drogon::utils::parseTraceparent(
                         req->getHeader("traceparent"), parsedContext))
            {
                traceContext = &parsedContext;
            }
            if (traceContext != nullptr)
            {
                const auto traceparent =
                    drogon::utils::formatTraceparent(*traceContext);
                if (traceparent.size() >= 35)
                    appendStringField(
                        "trace_id",
                        std::string_view(traceparent).substr(3, 32));
            }
        }
        appendIntField("ts_us", start.microSecondsSinceEpoch());
        const auto &userAgent = req->getHeader("user-agent");
        if (!userAgent.empty())
        {
            appendStringField(
                "user_agent",
                std::string_view(userAgent).substr(0, 256));
        }
        auditBuf.push_back('}');
        stream.append(auditBuf.data(), auditBuf.size());
        if (auditBuf.capacity() > 65536)
            auditBuf.shrink_to_fit();
        restoreNow();
        return;
    }
    for (auto &func : logFunctions_)
    {
        func(stream, req, resp);
    }
    restoreNow();
}

void AccessLogger::createLogFunctions(std::string format)
{
    std::string rawString;
    while (!format.empty())
    {
        LOG_TRACE << format;
        auto pos = format.find('$');
        if (pos != std::string::npos)
        {
            rawString += format.substr(0, pos);

            format = format.substr(pos);
            std::regex e{"^\\$[a-zA-Z0-9\\-_]+"};
            std::smatch m;
            if (std::regex_search(format, m, e))
            {
                if (!rawString.empty())
                {
                    logFunctions_.emplace_back(
                        [rawString](ultrantor::LogStream &stream,
                                    const drogon::HttpRequestPtr &,
                                    const drogon::HttpResponsePtr &) {
                            stream << rawString;
                        });
                    rawString.clear();
                }
                auto placeholder = m[0];
                logFunctions_.emplace_back(newLogFunction(placeholder));
                format = m.suffix().str();
            }
            else
            {
                rawString += '$';
                format = format.substr(1);
            }
        }
        else
        {
            rawString += format;
            break;
        }
    }
    if (!rawString.empty())
    {
        logFunctions_.emplace_back(
            [rawString =
                 std::move(rawString)](ultrantor::LogStream &stream,
                                       const drogon::HttpRequestPtr &,
                                       const drogon::HttpResponsePtr &) {
                stream << rawString << "\n";
            });
    }
    else
    {
        logFunctions_.emplace_back(
            [](ultrantor::LogStream &stream,
               const drogon::HttpRequestPtr &,
               const drogon::HttpResponsePtr &) { stream << "\n"; });
    }
}

AccessLogger::LogFunction AccessLogger::newLogFunction(
    const std::string &placeholder)
{
    auto iter = logFunctionMap_.find(placeholder);
    if (iter != logFunctionMap_.end())
    {
        return iter->second;
    }
    if (placeholder.find("$http_") == 0 && placeholder.size() > 6)
    {
        auto headerName = placeholder.substr(6);
        return [headerName =
                    std::move(headerName)](ultrantor::LogStream &stream,
                                           const drogon::HttpRequestPtr &req,
                                           const drogon::HttpResponsePtr &) {
            outputReqHeader(stream, req, headerName);
        };
    }
    if (placeholder.find("$cookie_") == 0 && placeholder.size() > 8)
    {
        auto cookieName = placeholder.substr(8);
        return [cookieName =
                    std::move(cookieName)](ultrantor::LogStream &stream,
                                           const drogon::HttpRequestPtr &req,
                                           const drogon::HttpResponsePtr &) {
            outputReqCookie(stream, req, cookieName);
        };
    }
    if (placeholder.find("$upstream_http_") == 0 && placeholder.size() > 15)
    {
        auto headerName = placeholder.substr(15);
        return [headerName = std::move(
                    headerName)](ultrantor::LogStream &stream,
                                 const drogon::HttpRequestPtr &,
                                 const drogon::HttpResponsePtr &resp) {
            outputRespHeader(stream, resp, headerName);
        };
    }
    return [placeholder](ultrantor::LogStream &stream,
                         const drogon::HttpRequestPtr &,
                         const drogon::HttpResponsePtr &) {
        stream << placeholder;
    };
}

void AccessLogger::outputReqPath(ultrantor::LogStream &stream,
                                 const drogon::HttpRequestPtr &req,
                                 const drogon::HttpResponsePtr &)
{
    stream << req->path();
}

void AccessLogger::outputDate(ultrantor::LogStream &stream,
                              const drogon::HttpRequestPtr &,
                              const drogon::HttpResponsePtr &) const
{
    if (useCustomTimeFormat_)
    {
        if (useLocalTime_)
        {
            stream << currentLogNow().toCustomFormattedStringLocal(
                timeFormat_, showMicroseconds_);
        }
        else
        {
            stream << currentLogNow().toCustomFormattedString(
                timeFormat_, showMicroseconds_);
        }
    }
    else
    {
        if (useLocalTime_)
        {
            stream << currentLogNow().toFormattedStringLocal(
                showMicroseconds_);
        }
        else
        {
            stream << currentLogNow().toFormattedString(showMicroseconds_);
        }
    }
}

void AccessLogger::outputReqDate(ultrantor::LogStream &stream,
                                 const drogon::HttpRequestPtr &req,
                                 const drogon::HttpResponsePtr &) const
{
    if (useCustomTimeFormat_)
    {
        if (useLocalTime_)
        {
            stream << req->creationDate().toCustomFormattedStringLocal(
                timeFormat_, showMicroseconds_);
        }
        else
        {
            stream << req->creationDate().toCustomFormattedString(
                timeFormat_, showMicroseconds_);
        }
    }
    else
    {
        if (useLocalTime_)
        {
            stream << req->creationDate().toFormattedStringLocal(
                showMicroseconds_);
        }
        else
        {
            stream << req->creationDate().toFormattedString(showMicroseconds_);
        }
    }
}
void AccessLogger::outputReqQuery(ultrantor::LogStream &stream,
                                  const drogon::HttpRequestPtr &req,
                                  const drogon::HttpResponsePtr &)
{
    stream << req->query();
}
void AccessLogger::outputReqURL(ultrantor::LogStream &stream,
                                const drogon::HttpRequestPtr &req,
                                const drogon::HttpResponsePtr &)
{
    auto &query = req->query();
    if (query.empty())
    {
        stream << req->path();
    }
    else
    {
        stream << req->path() << '?' << query;
    }
}
void AccessLogger::outputVersion(ultrantor::LogStream &stream,
                                 const drogon::HttpRequestPtr &req,
                                 const drogon::HttpResponsePtr &)
{
    stream << req->versionString();
}
void AccessLogger::outputReqLine(ultrantor::LogStream &stream,
                                 const drogon::HttpRequestPtr &req,
                                 const drogon::HttpResponsePtr &)
{
    auto &query = req->query();
    if (query.empty())
    {
        stream << req->methodString() << " " << req->path() << " "
               << req->versionString();
    }
    else
    {
        stream << req->methodString() << " " << req->path() << '?' << query
               << " " << req->versionString();
    }
}

void AccessLogger::outputRemoteAddr(ultrantor::LogStream &stream,
                                    const drogon::HttpRequestPtr &req,
                                    const drogon::HttpResponsePtr &)
{
    char ipBuf[64];
    const auto ipPort = formatIpPort(useRealIp_
                                         ? RealIpResolver::GetRealAddr(req)
                                         : req->peerAddr(),
                                     ipBuf,
                                     sizeof(ipBuf));
    stream.append(ipPort.data(), ipPort.size());
}

void AccessLogger::outputLocalAddr(ultrantor::LogStream &stream,
                                   const drogon::HttpRequestPtr &req,
                                   const drogon::HttpResponsePtr &)
{
    char ipBuf[64];
    const auto ipPort =
        formatIpPort(req->localAddr(), ipBuf, sizeof(ipBuf));
    stream.append(ipPort.data(), ipPort.size());
}

void AccessLogger::outputReqLength(ultrantor::LogStream &stream,
                                   const drogon::HttpRequestPtr &req,
                                   const drogon::HttpResponsePtr &)
{
    stream << req->body().length();
}

void AccessLogger::outputRespLength(ultrantor::LogStream &stream,
                                    const drogon::HttpRequestPtr &,
                                    const drogon::HttpResponsePtr &resp)
{
    stream << resp->body().length();
}

void AccessLogger::outputMethod(ultrantor::LogStream &stream,
                                const drogon::HttpRequestPtr &req,
                                const drogon::HttpResponsePtr &)
{
    stream << req->methodString();
}

void AccessLogger::outputThreadNumber(ultrantor::LogStream &stream,
                                      const drogon::HttpRequestPtr &,
                                      const drogon::HttpResponsePtr &)
{
#ifdef __linux__
    static thread_local pid_t threadId_{0};
#else
    static thread_local uint64_t threadId_{0};
#endif
#ifdef __linux__
    if (threadId_ == 0)
        threadId_ = static_cast<pid_t>(::syscall(SYS_gettid));
#elif defined __FreeBSD__
    if (threadId_ == 0)
    {
        threadId_ = pthread_getthreadid_np();
    }
#elif defined __OpenBSD__
    if (threadId_ == 0)
    {
        threadId_ = getthrid();
    }
#elif defined _WIN32 || defined __HAIKU__
    if (threadId_ == 0)
    {
        std::stringstream ss;
        ss << std::this_thread::get_id();
        threadId_ = std::stoull(ss.str());
    }
#else
    if (threadId_ == 0)
    {
        pthread_threadid_np(NULL, &threadId_);
    }
#endif
    stream << threadId_;
}
void AccessLogger::outputReqHeader(ultrantor::LogStream &stream,
                                   const drogon::HttpRequestPtr &req,
                                   const std::string &headerName)
{
    stream << headerName << ": " << req->getHeader(headerName);
}
void AccessLogger::outputReqCookie(ultrantor::LogStream &stream,
                                   const drogon::HttpRequestPtr &req,
                                   const std::string &cookie)
{
    stream << "(cookie)" << cookie << "=" << req->getCookie(cookie);
}
void AccessLogger::outputRespHeader(ultrantor::LogStream &stream,
                                    const drogon::HttpResponsePtr &resp,
                                    const std::string &headerName)
{
    stream << headerName << ": " << resp->getHeader(headerName);
}
void AccessLogger::outputStatusString(ultrantor::LogStream &stream,
                                      const drogon::HttpRequestPtr &,
                                      const drogon::HttpResponsePtr &resp)
{
    int code = resp->getStatusCode();
    stream << code << " " << statusCodeToString(code);
}
void AccessLogger::outputStatusCode(ultrantor::LogStream &stream,
                                    const drogon::HttpRequestPtr &,
                                    const drogon::HttpResponsePtr &resp)
{
    stream << resp->getStatusCode();
}
void AccessLogger::outputProcessingTime(ultrantor::LogStream &stream,
                                        const drogon::HttpRequestPtr &req,
                                        const drogon::HttpResponsePtr &)
{
    auto start = req->creationDate();
    auto end = currentLogNow();
    auto duration =
        end.microSecondsSinceEpoch() - start.microSecondsSinceEpoch();
    auto seconds = static_cast<double>(duration) / 1000000.0;
    stream << seconds;
}
void AccessLogger::outputRespContentType(ultrantor::LogStream &stream,
                                         const drogon::HttpRequestPtr &,
                                         const drogon::HttpResponsePtr &resp)
{
    stream << resp->contentTypeString();
}
