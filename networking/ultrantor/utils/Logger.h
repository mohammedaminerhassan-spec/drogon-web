#pragma once

#include <ultrantor/utils/NonCopyable.h>
#include <ultrantor/utils/Date.h>
#include <ultrantor/utils/LogStream.h>
#include <ultrantor/exports.h>
#include <atomic>
#include <cstring>
#include <functional>
#include <iostream>
#include <mutex>
#include <vector>
namespace spdlog
{
class logger;
}
#include <memory>

#define ULTRANTOR_IF_(cond) for (int _r = 0; _r == 0 && (cond); _r = 1)

namespace ultrantor
{
class ULTRANTOR_EXPORT Logger : public NonCopyable
{
  public:
    enum LogLevel
    {
        kTrace = 0,
        kDebug,
        kInfo,
        kWarn,
        kError,
        kFatal,
        kNumberOfLogLevels
    };
    class SourceFile
    {
      public:
        template <int N>
        inline SourceFile(const char (&arr)[N]) : data_(arr), size_(N - 1)
        {
#ifndef _MSC_VER
            const char *slash = strrchr(data_, '/');
#else
            const char *slash = strrchr(data_, '\\');
#endif
            if (slash)
            {
                data_ = slash + 1;
                size_ -= static_cast<int>(data_ - arr);
            }
        }

        explicit SourceFile(const char *filename = nullptr) : data_(filename)
        {
            if (!filename)
            {
                size_ = 0;
                return;
            }
#ifndef _MSC_VER
            const char *slash = strrchr(filename, '/');
#else
            const char *slash = strrchr(filename, '\\');
#endif
            if (slash)
            {
                data_ = slash + 1;
            }
            size_ = static_cast<int>(strlen(data_));
        }

        const char *data_;
        int size_;
    };
    Logger(SourceFile file, int line);
    Logger(SourceFile file, int line, LogLevel level);
    Logger(SourceFile file, int line, bool isSysErr);
    Logger(SourceFile file, int line, LogLevel level, const char *func);
    Logger();
    Logger(LogLevel level);
    Logger(bool isSysErr);

    ~Logger();
    Logger &setIndex(int index)
    {
        index_ = index;
        return *this;
    }
    LogStream &stream();
    static void setOutputFunction(
        std::function<void(const char *msg, const uint64_t len)> outputFunc,
        std::function<void()> flushFunc,
        int index = -1)
    {
        std::lock_guard<std::mutex> lock(configMutex_());
        if (index < 0)
        {
            defaultOutputFunc_() =
                std::make_shared<OutputFunction>(std::move(outputFunc));
            defaultFlushFunc_() =
                std::make_shared<FlushFunction>(std::move(flushFunc));
        }
        else
        {
            setIndexedFuncsLocked_(std::move(outputFunc),
                                   std::move(flushFunc),
                                   static_cast<size_t>(index));
        }
    }
    static void setLogLevel(LogLevel level)
    {
        logLevel_().store(level, std::memory_order_relaxed);
    }
    static LogLevel logLevel()
    {
        return logLevel_().load(std::memory_order_relaxed);
    }
    static bool displayLocalTime()
    {
        return displayLocalTime_().load(std::memory_order_relaxed);
    }
    static void setDisplayLocalTime(bool showLocalTime)
    {
        displayLocalTime_().store(showLocalTime, std::memory_order_relaxed);
    }
    static bool hasSpdLogSupport();
    static void enableSpdLog(int index,
                             std::shared_ptr<spdlog::logger> logger = {});
    inline static void enableSpdLog(std::shared_ptr<spdlog::logger> logger = {})
    {
        enableSpdLog(-1, logger);
    }
    static void disableSpdLog(int index);
    static void disableSpdLog()
    {
        disableSpdLog(-1);
    }
    static std::shared_ptr<spdlog::logger> getSpdLogger(int index = -1);
    static std::shared_ptr<spdlog::logger> getDefaultSpdLogger(int index);

  protected:
    static void defaultOutputFunction(const char *msg, const uint64_t len)
    {
        fwrite(msg, 1, static_cast<size_t>(len), stdout);
    }
    static void defaultFlushFunction()
    {
        fflush(stdout);
    }
    void formatTime();

    using OutputFunction =
        std::function<void(const char *msg, const uint64_t len)>;
    using FlushFunction = std::function<void()>;

    static std::mutex &configMutex_()
    {
        static std::mutex mtx;
        return mtx;
    }
    static std::atomic<bool> &displayLocalTime_()
    {
        static std::atomic<bool> showLocalTime{false};
        return showLocalTime;
    }
    static std::atomic<LogLevel> &logLevel_()
    {
#ifdef RELEASE
        static std::atomic<LogLevel> logLevel{LogLevel::kInfo};
#else
        static std::atomic<LogLevel> logLevel{LogLevel::kDebug};
#endif
        return logLevel;
    }
    static std::shared_ptr<OutputFunction> &defaultOutputFunc_();
    static std::shared_ptr<FlushFunction> &defaultFlushFunc_();
    static std::vector<std::shared_ptr<OutputFunction>> &outputFuncs_();
    static std::vector<std::shared_ptr<FlushFunction>> &flushFuncs_();

    static void setIndexedFuncsLocked_(OutputFunction outputFunc,
                                       FlushFunction flushFunc,
                                       size_t index)
    {
        auto &outputFuncs = outputFuncs_();
        auto &flushFuncs = flushFuncs_();
        if (outputFuncs.size() <= index)
        {
            outputFuncs.resize(index + 1);
            for (size_t i = 0; i < outputFuncs.size(); ++i)
            {
                if (!outputFuncs[i])
                {
                    outputFuncs[i] =
                        std::make_shared<OutputFunction>(*defaultOutputFunc_());
                }
            }
        }
        if (flushFuncs.size() <= index)
        {
            flushFuncs.resize(index + 1);
            for (size_t i = 0; i < flushFuncs.size(); ++i)
            {
                if (!flushFuncs[i])
                {
                    flushFuncs[i] =
                        std::make_shared<FlushFunction>(*defaultFlushFunc_());
                }
            }
        }
        outputFuncs[index] =
            std::make_shared<OutputFunction>(std::move(outputFunc));
        flushFuncs[index] =
            std::make_shared<FlushFunction>(std::move(flushFunc));
    }

    static std::shared_ptr<OutputFunction> outputFuncSnapshot_(int index);
    static std::shared_ptr<FlushFunction> flushFuncSnapshot_(int index);
    friend class RawLogger;
    LogStream logStream_;
    Date date_{Date::now()};
    SourceFile sourceFile_;
    int fileLine_;
    LogLevel level_;
    int index_{-1};
    const char *func_{nullptr};
    std::size_t spdLogMessageOffset_{0};
};
class ULTRANTOR_EXPORT RawLogger : public NonCopyable
{
  public:
    ~RawLogger();
    RawLogger &setIndex(int index)
    {
        index_ = index;
        return *this;
    }
    LogStream &stream()
    {
        return logStream_;
    }

  private:
    LogStream logStream_;
    int index_{-1};
};
#ifdef NDEBUG
#define LOG_TRACE                                                          \
    ULTRANTOR_IF_(0)                                                         \
    ultrantor::Logger(__FILE__, __LINE__, ultrantor::Logger::kTrace, __func__) \
        .stream()
#else
#define LOG_TRACE                                                          \
    ULTRANTOR_IF_(ultrantor::Logger::logLevel() <= ultrantor::Logger::kTrace)    \
    ultrantor::Logger(__FILE__, __LINE__, ultrantor::Logger::kTrace, __func__) \
        .stream()
#define LOG_TRACE_TO(index)                                                \
    ULTRANTOR_IF_(ultrantor::Logger::logLevel() <= ultrantor::Logger::kTrace)    \
    ultrantor::Logger(__FILE__, __LINE__, ultrantor::Logger::kTrace, __func__) \
        .setIndex(index)                                                   \
        .stream()

#endif

#define LOG_DEBUG                                                          \
    ULTRANTOR_IF_(ultrantor::Logger::logLevel() <= ultrantor::Logger::kDebug)    \
    ultrantor::Logger(__FILE__, __LINE__, ultrantor::Logger::kDebug, __func__) \
        .stream()
#define LOG_DEBUG_TO(index)                                                \
    ULTRANTOR_IF_(ultrantor::Logger::logLevel() <= ultrantor::Logger::kDebug)    \
    ultrantor::Logger(__FILE__, __LINE__, ultrantor::Logger::kDebug, __func__) \
        .setIndex(index)                                                   \
        .stream()
#define LOG_INFO                                                       \
    ULTRANTOR_IF_(ultrantor::Logger::logLevel() <= ultrantor::Logger::kInfo) \
    ultrantor::Logger(__FILE__, __LINE__).stream()
#define LOG_INFO_TO(index)                                             \
    ULTRANTOR_IF_(ultrantor::Logger::logLevel() <= ultrantor::Logger::kInfo) \
    ultrantor::Logger(__FILE__, __LINE__).setIndex(index).stream()
#define LOG_WARN \
    ultrantor::Logger(__FILE__, __LINE__, ultrantor::Logger::kWarn).stream()
#define LOG_WARN_TO(index)                                      \
    ultrantor::Logger(__FILE__, __LINE__, ultrantor::Logger::kWarn) \
        .setIndex(index)                                        \
        .stream()
#define LOG_ERROR \
    ultrantor::Logger(__FILE__, __LINE__, ultrantor::Logger::kError).stream()
#define LOG_ERROR_TO(index)                                      \
    ultrantor::Logger(__FILE__, __LINE__, ultrantor::Logger::kError) \
        .setIndex(index)                                         \
        .stream()
#define LOG_FATAL \
    ultrantor::Logger(__FILE__, __LINE__, ultrantor::Logger::kFatal).stream()
#define LOG_FATAL_TO(index)                                      \
    ultrantor::Logger(__FILE__, __LINE__, ultrantor::Logger::kFatal) \
        .setIndex(index)                                         \
        .stream()
#define LOG_SYSERR ultrantor::Logger(__FILE__, __LINE__, true).stream()
#define LOG_SYSERR_TO(index) \
    ultrantor::Logger(__FILE__, __LINE__, true).setIndex(index).stream()
#define LOG_COMPACT_DEBUG                                               \
    ULTRANTOR_IF_(ultrantor::Logger::logLevel() <= ultrantor::Logger::kDebug) \
    ultrantor::Logger(ultrantor::Logger::kDebug).stream()
#define LOG_COMPACT_DEBUG_TO(index)                                     \
    ULTRANTOR_IF_(ultrantor::Logger::logLevel() <= ultrantor::Logger::kDebug) \
    ultrantor::Logger(ultrantor::Logger::kDebug).setIndex(index).stream()
#define LOG_COMPACT_INFO                                               \
    ULTRANTOR_IF_(ultrantor::Logger::logLevel() <= ultrantor::Logger::kInfo) \
    ultrantor::Logger().stream()
#define LOG_COMPACT_INFO_TO(index)                                     \
    ULTRANTOR_IF_(ultrantor::Logger::logLevel() <= ultrantor::Logger::kInfo) \
    ultrantor::Logger().setIndex(index).stream()
#define LOG_COMPACT_WARN ultrantor::Logger(ultrantor::Logger::kWarn).stream()
#define LOG_COMPACT_WARN_TO(index) \
    ultrantor::Logger(ultrantor::Logger::kWarn).setIndex(index).stream()
#define LOG_COMPACT_ERROR ultrantor::Logger(ultrantor::Logger::kError).stream()
#define LOG_COMPACT_ERROR_TO(index) \
    ultrantor::Logger(ultrantor::Logger::kError).setIndex(index).stream()
#define LOG_COMPACT_FATAL ultrantor::Logger(ultrantor::Logger::kFatal).stream()
#define LOG_COMPACT_FATAL_TO(index) \
    ultrantor::Logger(ultrantor::Logger::kFatal).setIndex(index).stream()
#define LOG_COMPACT_SYSERR ultrantor::Logger(true).stream()
#define LOG_COMPACT_SYSERR_TO(index) \
    ultrantor::Logger(true).setIndex(index).stream()
#define LOG_RAW ultrantor::RawLogger().stream()
#define LOG_RAW_TO(index) ultrantor::RawLogger().setIndex(index).stream()

#define LOG_TRACE_IF(cond)                                                  \
    ULTRANTOR_IF_((ultrantor::Logger::logLevel() <= ultrantor::Logger::kTrace) && \
                (cond))                                                     \
    ultrantor::Logger(__FILE__, __LINE__, ultrantor::Logger::kTrace, __func__)  \
        .stream()
#define LOG_DEBUG_IF(cond)                                                  \
    ULTRANTOR_IF_((ultrantor::Logger::logLevel() <= ultrantor::Logger::kDebug) && \
                (cond))                                                     \
    ultrantor::Logger(__FILE__, __LINE__, ultrantor::Logger::kDebug, __func__)  \
        .stream()
#define LOG_INFO_IF(cond)                                                  \
    ULTRANTOR_IF_((ultrantor::Logger::logLevel() <= ultrantor::Logger::kInfo) && \
                (cond))                                                    \
    ultrantor::Logger(__FILE__, __LINE__).stream()
#define LOG_WARN_IF(cond) \
    ULTRANTOR_IF_(cond)     \
    ultrantor::Logger(__FILE__, __LINE__, ultrantor::Logger::kWarn).stream()
#define LOG_ERROR_IF(cond) \
    ULTRANTOR_IF_(cond)      \
    ultrantor::Logger(__FILE__, __LINE__, ultrantor::Logger::kError).stream()
#define LOG_FATAL_IF(cond) \
    ULTRANTOR_IF_(cond)      \
    ultrantor::Logger(__FILE__, __LINE__, ultrantor::Logger::kFatal).stream()

#ifdef NDEBUG
#define DLOG_TRACE                                                         \
    ULTRANTOR_IF_(0)                                                         \
    ultrantor::Logger(__FILE__, __LINE__, ultrantor::Logger::kTrace, __func__) \
        .stream()
#define DLOG_DEBUG                                                         \
    ULTRANTOR_IF_(0)                                                         \
    ultrantor::Logger(__FILE__, __LINE__, ultrantor::Logger::kDebug, __func__) \
        .stream()
#define DLOG_INFO  \
    ULTRANTOR_IF_(0) \
    ultrantor::Logger(__FILE__, __LINE__).stream()
#define DLOG_WARN  \
    ULTRANTOR_IF_(0) \
    ultrantor::Logger(__FILE__, __LINE__, ultrantor::Logger::kWarn).stream()
#define DLOG_ERROR \
    ULTRANTOR_IF_(0) \
    ultrantor::Logger(__FILE__, __LINE__, ultrantor::Logger::kError).stream()
#define DLOG_FATAL \
    ULTRANTOR_IF_(0) \
    ultrantor::Logger(__FILE__, __LINE__, ultrantor::Logger::kFatal).stream()

#define DLOG_TRACE_IF(cond)                                                \
    ULTRANTOR_IF_(0)                                                         \
    ultrantor::Logger(__FILE__, __LINE__, ultrantor::Logger::kTrace, __func__) \
        .stream()
#define DLOG_DEBUG_IF(cond)                                                \
    ULTRANTOR_IF_(0)                                                         \
    ultrantor::Logger(__FILE__, __LINE__, ultrantor::Logger::kDebug, __func__) \
        .stream()
#define DLOG_INFO_IF(cond) \
    ULTRANTOR_IF_(0)         \
    ultrantor::Logger(__FILE__, __LINE__).stream()
#define DLOG_WARN_IF(cond) \
    ULTRANTOR_IF_(0)         \
    ultrantor::Logger(__FILE__, __LINE__, ultrantor::Logger::kWarn).stream()
#define DLOG_ERROR_IF(cond) \
    ULTRANTOR_IF_(0)          \
    ultrantor::Logger(__FILE__, __LINE__, ultrantor::Logger::kError).stream()
#define DLOG_FATAL_IF(cond) \
    ULTRANTOR_IF_(0)          \
    ultrantor::Logger(__FILE__, __LINE__, ultrantor::Logger::kFatal).stream()
#else
#define DLOG_TRACE                                                         \
    ULTRANTOR_IF_(ultrantor::Logger::logLevel() <= ultrantor::Logger::kTrace)    \
    ultrantor::Logger(__FILE__, __LINE__, ultrantor::Logger::kTrace, __func__) \
        .stream()
#define DLOG_DEBUG                                                         \
    ULTRANTOR_IF_(ultrantor::Logger::logLevel() <= ultrantor::Logger::kDebug)    \
    ultrantor::Logger(__FILE__, __LINE__, ultrantor::Logger::kDebug, __func__) \
        .stream()
#define DLOG_INFO                                                      \
    ULTRANTOR_IF_(ultrantor::Logger::logLevel() <= ultrantor::Logger::kInfo) \
    ultrantor::Logger(__FILE__, __LINE__).stream()
#define DLOG_WARN \
    ultrantor::Logger(__FILE__, __LINE__, ultrantor::Logger::kWarn).stream()
#define DLOG_ERROR \
    ultrantor::Logger(__FILE__, __LINE__, ultrantor::Logger::kError).stream()
#define DLOG_FATAL \
    ultrantor::Logger(__FILE__, __LINE__, ultrantor::Logger::kFatal).stream()

#define DLOG_TRACE_IF(cond)                                                 \
    ULTRANTOR_IF_((ultrantor::Logger::logLevel() <= ultrantor::Logger::kTrace) && \
                (cond))                                                     \
    ultrantor::Logger(__FILE__, __LINE__, ultrantor::Logger::kTrace, __func__)  \
        .stream()
#define DLOG_DEBUG_IF(cond)                                                 \
    ULTRANTOR_IF_((ultrantor::Logger::logLevel() <= ultrantor::Logger::kDebug) && \
                (cond))                                                     \
    ultrantor::Logger(__FILE__, __LINE__, ultrantor::Logger::kDebug, __func__)  \
        .stream()
#define DLOG_INFO_IF(cond)                                                 \
    ULTRANTOR_IF_((ultrantor::Logger::logLevel() <= ultrantor::Logger::kInfo) && \
                (cond))                                                    \
    ultrantor::Logger(__FILE__, __LINE__).stream()
#define DLOG_WARN_IF(cond) \
    ULTRANTOR_IF_(cond)      \
    ultrantor::Logger(__FILE__, __LINE__, ultrantor::Logger::kWarn).stream()
#define DLOG_ERROR_IF(cond) \
    ULTRANTOR_IF_(cond)       \
    ultrantor::Logger(__FILE__, __LINE__, ultrantor::Logger::kError).stream()
#define DLOG_FATAL_IF(cond) \
    ULTRANTOR_IF_(cond)       \
    ultrantor::Logger(__FILE__, __LINE__, ultrantor::Logger::kFatal).stream()
#endif

ULTRANTOR_EXPORT const char *strerror_tl(int savedErrno);
}
