#include <ultrantor/utils/Logger.h>
#include <stdio.h>
#include <thread>
#ifdef __unix__
#include <unistd.h>
#include <sys/syscall.h>
#include <sstream>
#elif defined __HAIKU__
#include <sstream>
#include <unistd.h>
#elif defined _WIN32
#include <sstream>
#endif
#ifdef ULTRANTOR_SPDLOG_SUPPORT
#include <spdlog/spdlog.h>
#include <map>
#include <mutex>
#endif
#if (__cplusplus >= 201703L) || \
    (defined(_MSVC_LANG) &&     \
     (_MSVC_LANG >=             \
      201703L))
#include <algorithm>
#else
namespace std
{
inline ultrantor::Logger::LogLevel clamp(ultrantor::Logger::LogLevel v,
                                       ultrantor::Logger::LogLevel min,
                                       ultrantor::Logger::LogLevel max)
{
    return (v < min) ? min : (v > max) ? max : v;
}
}
#endif
#if defined __FreeBSD__
#include <pthread_np.h>
#endif

namespace ultrantor
{
class T
{
  public:
    T(const char *str, unsigned len) : str_(str), len_(len)
    {
        assert(strlen(str) == len_);
    }

    const char *str_;
    const unsigned len_;
};

const char *strerror_tl(int savedErrno)
{
#ifndef _MSC_VER
    return strerror(savedErrno);
#else
    static thread_local char errMsg[64];
    (void)strerror_s<sizeof errMsg>(errMsg, savedErrno);
    return errMsg;
#endif
}

inline LogStream &operator<<(LogStream &s, T v)
{
    s.append(v.str_, v.len_);
    return s;
}

inline LogStream &operator<<(LogStream &s, const Logger::SourceFile &v)
{
    s.append(v.data_, v.size_);
    return s;
}

}
using namespace ultrantor;

static thread_local uint64_t lastSecond_{0};
static thread_local char lastTimeString_[32] = {0};
#ifdef __linux__
static thread_local pid_t threadId_{0};
#else
static thread_local uint64_t threadId_{0};
#endif
void Logger::formatTime()
{
    uint64_t now = static_cast<uint64_t>(date_.secondsSinceEpoch());
    uint64_t microSec =
        static_cast<uint64_t>(date_.microSecondsSinceEpoch() -
                              date_.roundSecond().microSecondsSinceEpoch());
    const bool showLocalTime =
        displayLocalTime_().load(std::memory_order_relaxed);
    if (now != lastSecond_)
    {
        lastSecond_ = now;
        if (showLocalTime)
        {
#ifndef _MSC_VER
            strncpy(lastTimeString_,
                    date_.toFormattedStringLocal(false).c_str(),
                    sizeof(lastTimeString_) - 1);
#else
            strncpy_s<sizeof lastTimeString_>(
                lastTimeString_,
                date_.toFormattedStringLocal(false).c_str(),
                sizeof(lastTimeString_) - 1);
#endif
        }
        else
        {
#ifndef _MSC_VER
            strncpy(lastTimeString_,
                    date_.toFormattedString(false).c_str(),
                    sizeof(lastTimeString_) - 1);
#else
            strncpy_s<sizeof lastTimeString_>(
                lastTimeString_,
                date_.toFormattedString(false).c_str(),
                sizeof(lastTimeString_) - 1);
#endif
        }
    }
    logStream_ << T(lastTimeString_, 17);
    char tmp[12];
    tmp[0] = '.';
    {
        uint64_t rem = microSec;
        for (int i = 6; i >= 1; --i)
        {
            tmp[i] = static_cast<char>('0' + (rem % 10));
            rem /= 10;
        }
    }
    if (showLocalTime)
    {
        tmp[7] = ' ';
        logStream_ << T(tmp, 8);
    }
    else
    {
        tmp[7] = ' ';
        tmp[8] = 'U';
        tmp[9] = 'T';
        tmp[10] = 'C';
        tmp[11] = ' ';
        logStream_ << T(tmp, 12);
    }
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
#elif defined __sun
    if (threadId_ == 0)
    {
        threadId_ = static_cast<uint64_t>(pthread_self());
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
    logStream_ << threadId_;
}
static const char *logLevelStr[Logger::LogLevel::kNumberOfLogLevels] = {
    " TRACE ",
    " DEBUG ",
    " INFO  ",
    " WARN  ",
    " ERROR ",
    " FATAL ",
};

Logger::Logger(SourceFile file, int line)
    : sourceFile_(file), fileLine_(line), level_(kInfo)
{
    formatTime();
    logStream_ << T(logLevelStr[level_], 7);
#ifdef ULTRANTOR_SPDLOG_SUPPORT
    spdLogMessageOffset_ = logStream_.bufferLength();
#endif
}
Logger::Logger(SourceFile file, int line, LogLevel level)
    : sourceFile_(file),
      fileLine_(line),
      level_(std::clamp(level, kTrace, kFatal))
{
    formatTime();
    logStream_ << T(logLevelStr[level_], 7);
#ifdef ULTRANTOR_SPDLOG_SUPPORT
    spdLogMessageOffset_ = logStream_.bufferLength();
#endif
}
Logger::Logger(SourceFile file, int line, LogLevel level, const char *func)
    : sourceFile_(file),
      fileLine_(line),
      level_(std::clamp(level, kTrace, kFatal))
#ifdef ULTRANTOR_SPDLOG_SUPPORT
      ,
      func_(func)
#endif
{
    formatTime();
    logStream_ << T(logLevelStr[level_], 7) << "[" << func << "] ";
#ifdef ULTRANTOR_SPDLOG_SUPPORT
    spdLogMessageOffset_ = logStream_.bufferLength();
#endif
}
Logger::Logger(SourceFile file, int line, bool)
    : sourceFile_(file), fileLine_(line), level_(kFatal)
{
    formatTime();
    logStream_ << T(logLevelStr[level_], 7);
#ifdef ULTRANTOR_SPDLOG_SUPPORT
    spdLogMessageOffset_ = logStream_.bufferLength();
#endif
    if (errno != 0)
    {
        logStream_ << strerror_tl(errno) << " (errno=" << errno << ") ";
    }
}
Logger::Logger() : level_(kInfo)
{
    formatTime();
    logStream_ << T(logLevelStr[level_], 7);
#ifdef ULTRANTOR_SPDLOG_SUPPORT
    spdLogMessageOffset_ = logStream_.bufferLength();
#endif
}
Logger::Logger(LogLevel level) : level_(std::clamp(level, kTrace, kFatal))
{
    formatTime();
    logStream_ << T(logLevelStr[level_], 7);
#ifdef ULTRANTOR_SPDLOG_SUPPORT
    spdLogMessageOffset_ = logStream_.bufferLength();
#endif
}
Logger::Logger(bool) : level_(kFatal)
{
    formatTime();
    logStream_ << T(logLevelStr[level_], 7);
#ifdef ULTRANTOR_SPDLOG_SUPPORT
    spdLogMessageOffset_ = logStream_.bufferLength();
#endif
    if (errno != 0)
    {
        logStream_ << strerror_tl(errno) << " (errno=" << errno << ") ";
    }
}

bool Logger::hasSpdLogSupport()
{
#ifdef ULTRANTOR_SPDLOG_SUPPORT
    return true;
#else
    return false;
#endif
}

#ifdef ULTRANTOR_SPDLOG_SUPPORT
static std::string defaultSpdLoggerName(int index)
{
    using namespace std::literals::string_literals;
    std::string loggerName = "ultrantor"s;
    if (index >= 0)
        loggerName.append(std::to_string(index));
    return loggerName;
}
static std::map<int, std::shared_ptr<spdlog::logger>> spdLoggers;
static std::map<int, std::shared_ptr<spdlog::logger>> rawSpdLoggers;
static std::mutex spdLoggersMtx;
#endif

std::shared_ptr<spdlog::logger> Logger::getDefaultSpdLogger(int index)
{
#ifdef ULTRANTOR_SPDLOG_SUPPORT
    auto loggerName = defaultSpdLoggerName(index);
    auto logger = spdlog::get(loggerName);
    if (logger)
        return logger;
    auto it = spdLoggers.begin();
    auto &sinks =
        ((it != spdLoggers.end() && it->second) ? it->second
                                                : spdlog::default_logger())
            ->sinks();
    logger = std::make_shared<spdlog::logger>(loggerName,
                                              sinks.begin(),
                                              sinks.end());
    logger->set_pattern("%Y%m%d %T.%f %6t %^%=8l%$ [%!] %v - %s:%#");
    logger->set_level(spdlog::level::trace);
    logger->flush_on(spdlog::level::err);
    spdlog::register_logger(logger);

    return logger;
#else
    (void)index;
    return {};
#endif
}

std::shared_ptr<spdlog::logger> Logger::getSpdLogger(int index)
{
#ifdef ULTRANTOR_SPDLOG_SUPPORT
    std::lock_guard<std::mutex> lck(spdLoggersMtx);
    auto it = spdLoggers.find((index < 0) ? -1 : index);
    return (it == spdLoggers.end()) ? std::shared_ptr<spdlog::logger>()
                                    : it->second;
#else
    (void)index;
    return {};
#endif
}

#ifdef ULTRANTOR_SPDLOG_SUPPORT
static std::shared_ptr<spdlog::logger> getRawSpdLogger(int index)
{
    if (index < -1)
        index = -1;
    std::lock_guard<std::mutex> lck(spdLoggersMtx);
    auto itMain = spdLoggers.find(index);
    auto itRaw = rawSpdLoggers.find(index);
    if (itMain == spdLoggers.end())
    {
        if (itRaw != rawSpdLoggers.end())
        {
            spdlog::drop(itRaw->second->name());
            rawSpdLoggers.erase(itRaw);
        }
        return {};
    }
    auto mainLogger = itMain->second;
    if (itRaw != rawSpdLoggers.end())
        return itRaw->second;
    auto rawLogger =
        std::make_shared<spdlog::logger>(mainLogger->name() + "_raw",
                                         mainLogger->sinks().begin(),
                                         mainLogger->sinks().end());
    rawLogger->set_pattern("%v");
    rawLogger->set_level(mainLogger->level());
    rawLogger->flush_on(mainLogger->flush_level());
    rawSpdLoggers[index] = rawLogger;
    spdlog::register_logger(rawLogger);
    return rawLogger;
}
#endif

void Logger::enableSpdLog(int index, std::shared_ptr<spdlog::logger> logger)
{
#ifdef ULTRANTOR_SPDLOG_SUPPORT
    if (index < -1)
        index = -1;
    std::lock_guard<std::mutex> lck(spdLoggersMtx);
    auto newLogger =
        logger ? std::move(logger) : getDefaultSpdLogger(index);
    spdLoggers[index] = std::move(newLogger);
#else
    (void)index;
    (void)logger;
#endif
}

void Logger::disableSpdLog(int index)
{
#ifdef ULTRANTOR_SPDLOG_SUPPORT
    std::lock_guard<std::mutex> lck(spdLoggersMtx);
    if (index < -1)
        index = -1;
    auto it = spdLoggers.find(index);
    if (it == spdLoggers.end())
        return;
    if (it->second->name() == defaultSpdLoggerName(index))
        spdlog::drop(it->second->name());
    spdLoggers.erase(it);
#else
    (void)index;
#endif
}

// Logger configuration storage (see the configuration comment in
// Logger.h). The snapshot pointers themselves are function-local
// statics (initialized once, thread-safe); their pointees are
// immutable and swapped by re-binding the pointer under configMutex_.
std::shared_ptr<Logger::OutputFunction> &Logger::defaultOutputFunc_()
{
    static std::shared_ptr<OutputFunction> func =
        std::make_shared<OutputFunction>(Logger::defaultOutputFunction);
    return func;
}

std::shared_ptr<Logger::FlushFunction> &Logger::defaultFlushFunc_()
{
    static std::shared_ptr<FlushFunction> func =
        std::make_shared<FlushFunction>(Logger::defaultFlushFunction);
    return func;
}

std::vector<std::shared_ptr<Logger::OutputFunction>> &Logger::outputFuncs_()
{
    static std::vector<std::shared_ptr<OutputFunction>> funcs;
    return funcs;
}

std::vector<std::shared_ptr<Logger::FlushFunction>> &Logger::flushFuncs_()
{
    static std::vector<std::shared_ptr<FlushFunction>> funcs;
    return funcs;
}

std::shared_ptr<Logger::OutputFunction> Logger::outputFuncSnapshot_(int index)
{
    std::lock_guard<std::mutex> lock(configMutex_());
    if (index < 0)
    {
        return defaultOutputFunc_();
    }
    auto &funcs = outputFuncs_();
    const size_t idx = static_cast<size_t>(index);
    if (funcs.size() <= idx)
    {
        funcs.resize(idx + 1);
        for (size_t i = 0; i < funcs.size(); ++i)
        {
            if (!funcs[i])
            {
                funcs[i] =
                    std::make_shared<OutputFunction>(*defaultOutputFunc_());
            }
        }
    }
    return funcs[idx];
}

std::shared_ptr<Logger::FlushFunction> Logger::flushFuncSnapshot_(int index)
{
    std::lock_guard<std::mutex> lock(configMutex_());
    if (index < 0)
    {
        return defaultFlushFunc_();
    }
    auto &funcs = flushFuncs_();
    const size_t idx = static_cast<size_t>(index);
    if (funcs.size() <= idx)
    {
        funcs.resize(idx + 1);
        for (size_t i = 0; i < funcs.size(); ++i)
        {
            if (!funcs[i])
            {
                funcs[i] =
                    std::make_shared<FlushFunction>(*defaultFlushFunc_());
            }
        }
    }
    return funcs[idx];
}

RawLogger::~RawLogger()
{
#ifdef ULTRANTOR_SPDLOG_SUPPORT
    auto logger = getRawSpdLogger(index_);
    if (logger)
    {
        auto msglen = logStream_.bufferLength();
        if ((msglen > 0) && (logStream_.bufferData()[msglen - 1] == '\n'))
            msglen--;
        logger->info(spdlog::string_view_t(logStream_.bufferData(), msglen));
        return;
    }
#endif
    auto oFunc = Logger::outputFuncSnapshot_(index_);
    if (!oFunc || !*oFunc)
        return;
    (*oFunc)(logStream_.bufferData(), logStream_.bufferLength());
}

Logger::~Logger()
{
#ifdef ULTRANTOR_SPDLOG_SUPPORT
    auto spdLogger = getSpdLogger(index_);
    if (spdLogger)
    {
        spdlog::source_loc spdLocation;
        if (sourceFile_.data_)
            spdLocation = {sourceFile_.data_, fileLine_, func_ ? func_ : ""};
        spdlog::string_view_t message(logStream_.bufferData(),
                                      logStream_.bufferLength());
        message.remove_prefix(spdLogMessageOffset_);
#if defined(SPDLOG_VERSION) && (SPDLOG_VERSION >= 10600)
        spdLogger->log(std::chrono::system_clock::time_point(
                           std::chrono::duration<int64_t, std::micro>(
                               date_.microSecondsSinceEpoch())),
                       spdLocation,
                       spdlog::level::level_enum(level_),
                       message);
#else
        spdLogger->log(spdLocation, spdlog::level::level_enum(level_), message);
#endif
        return;
    }
#endif
    if (sourceFile_.data_)
        logStream_ << T(" - ", 3) << sourceFile_ << ':' << fileLine_ << '\n';
    else
        logStream_ << '\n';
    auto oFunc = Logger::outputFuncSnapshot_(index_);
    if (!oFunc || !*oFunc)
        return;
    (*oFunc)(logStream_.bufferData(), logStream_.bufferLength());
    if (level_ >= kError)
    {
        auto fFunc = Logger::flushFuncSnapshot_(index_);
        if (fFunc && *fFunc)
            (*fFunc)();
    }
}
LogStream &Logger::stream()
{
    return logStream_;
}
