#pragma once

#include <drogon/exports.h>
#include <drogon/DrClassMap.h>
#include <drogon/DrObject.h>
#include <drogon/utils/FunctionTraits.h>
#include <drogon/utils/Utilities.h>
#include <drogon/HttpRequest.h>
#include <atomic>
#include <charconv>
#include <deque>
#include <limits>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace drogon
{
namespace internal
{
template <typename T>
struct BinderArgTypeTraits
{
    static const bool isValid = true;
};

template <typename T>
struct BinderArgTypeTraits<T *>
{
    static const bool isValid = false;
};

template <typename T>
struct BinderArgTypeTraits<T &>
{
    static const bool isValid = false;
};

template <typename T>
struct BinderArgTypeTraits<T &&>
{
    static const bool isValid = true;
};

template <typename T>
struct BinderArgTypeTraits<const T &&>
{
    static const bool isValid = false;
};

template <typename T>
struct BinderArgTypeTraits<const T &>
{
    static const bool isValid = true;
};

template <typename T>
T getHandlerArgumentValue(std::string &&p)
{
    if constexpr (internal::CanConstructFromString<T>::value)
    {
        return T(std::move(p));
    }
    else if constexpr (internal::CanConvertFromStringStream<T>::value)
    {
        T value{T()};
        if (!p.empty())
        {
            std::stringstream ss(std::move(p));
            ss >> value;
        }
        return value;
    }
    else if constexpr (internal::CanConvertFromString<T>::value)
    {
        T value;
        value = p;
        return value;
    }
    else
    {
        LOG_ERROR << "Can't convert string to type " << typeid(T).name();
        return T();
    }
}

template <>
inline std::string getHandlerArgumentValue<std::string>(std::string &&p)
{
    return std::move(p);
}

template <>
inline int getHandlerArgumentValue<int>(std::string &&p)
{
    return std::stoi(p);
}

template <>
inline long getHandlerArgumentValue<long>(std::string &&p)
{
    return std::stol(p);
}

template <>
inline long long getHandlerArgumentValue<long long>(std::string &&p)
{
    return std::stoll(p);
}

template <>
inline unsigned long getHandlerArgumentValue<unsigned long>(std::string &&p)
{
    return std::stoul(p);
}

template <>
inline unsigned long long getHandlerArgumentValue<unsigned long long>(
    std::string &&p)
{
    return std::stoull(p);
}

template <>
inline float getHandlerArgumentValue<float>(std::string &&p)
{
    return std::stof(p);
}

template <>
inline double getHandlerArgumentValue<double>(std::string &&p)
{
    return std::stod(p);
}

template <>
inline long double getHandlerArgumentValue<long double>(std::string &&p)
{
    return std::stold(p);
}

// Cursor-path conversion helpers. These replicate the std::stoi-family
// contract used by the specializations above (leading whitespace is
// skipped, a trailing suffix is ignored, invalid_argument when no
// digits are present, out_of_range on overflow) without allocating a
// std::string or throwing across the common case.
inline const char *skipBinderSpace(const char *begin, const char *end)
{
    while (begin < end &&
           (*begin == ' ' || *begin == '\t' || *begin == '\n' ||
            *begin == '\v' || *begin == '\f' || *begin == '\r'))
    {
        ++begin;
    }
    return begin;
}

template <typename T>
inline const char *binderStoName()
{
    if constexpr (std::is_same_v<T, int>)
        return "stoi";
    else if constexpr (std::is_same_v<T, long>)
        return "stol";
    else if constexpr (std::is_same_v<T, long long>)
        return "stoll";
    else if constexpr (std::is_same_v<T, unsigned long>)
        return "stoul";
    else if constexpr (std::is_same_v<T, unsigned long long>)
        return "stoull";
    else if constexpr (std::is_same_v<T, float>)
        return "stof";
    else if constexpr (std::is_same_v<T, double>)
        return "stod";
    else
        return "stold";
}

template <typename T>
inline T parseBinderIntegral(std::string_view p)
{
    const char *begin = skipBinderSpace(p.data(), p.data() + p.size());
    const char *const end = p.data() + p.size();
    bool negative = false;
    if (begin < end && (*begin == '+' || *begin == '-'))
    {
        negative = *begin == '-';
        ++begin;
    }
    if (begin >= end || *begin < '0' || *begin > '9')
        throw std::invalid_argument(binderStoName<T>());
    unsigned long long magnitude = 0;
#if defined(__cpp_lib_to_chars) && __cpp_lib_to_chars >= 201611L
    const auto parsed = std::from_chars(begin, end, magnitude);
    if (parsed.ec == std::errc::result_out_of_range)
        throw std::out_of_range(binderStoName<T>());
#else
    for (const char *digit = begin; digit < end && *digit >= '0' &&
                                       *digit <= '9';
         ++digit)
    {
        const unsigned int value = static_cast<unsigned int>(*digit - '0');
        if (magnitude >
            ((std::numeric_limits<unsigned long long>::max)() - value) / 10)
            throw std::out_of_range(binderStoName<T>());
        magnitude = magnitude * 10 + value;
    }
#endif
    if constexpr (std::is_signed_v<T>)
    {
        const unsigned long long limit =
            static_cast<unsigned long long>(
                (std::numeric_limits<T>::max)()) +
            (negative ? 1ULL : 0ULL);
        if (magnitude > limit)
            throw std::out_of_range(binderStoName<T>());
        if (!negative)
            return static_cast<T>(magnitude);
        if (magnitude == limit)
            return (std::numeric_limits<T>::min)();
        return static_cast<T>(-static_cast<long long>(magnitude));
    }
    else
    {
        if (magnitude >
            static_cast<unsigned long long>((std::numeric_limits<T>::max)()))
            throw std::out_of_range(binderStoName<T>());
        return negative ? static_cast<T>(0ULL - magnitude)
                        : static_cast<T>(magnitude);
    }
}

template <typename T>
inline T parseBinderFloating(std::string_view p)
{
    const char *begin = skipBinderSpace(p.data(), p.data() + p.size());
    const char *const end = p.data() + p.size();
    const char *valueBegin = begin;
    if (valueBegin < end &&
        (*valueBegin == '+' || *valueBegin == '-'))
    {
        if (*valueBegin == '+')
            ++valueBegin;
    }
    // std::stof also accepts hex floats and inf/nan spellings, which
    // std::from_chars does not; keep those on the legacy path.
    if (valueBegin >= end ||
        (*valueBegin >= 'a' && *valueBegin <= 'z') ||
        (*valueBegin >= 'A' && *valueBegin <= 'Z'))
    {
        return getHandlerArgumentValue<T>(std::string(p.data(), p.size()));
    }
#if defined(__cpp_lib_to_chars) && __cpp_lib_to_chars >= 201611L && \
    !defined(_LIBCPP_VERSION)
    T value{};
    const auto parsed = std::from_chars(valueBegin, end, value);
    if (parsed.ptr == valueBegin)
        throw std::invalid_argument(binderStoName<T>());
    if (parsed.ec == std::errc::result_out_of_range)
        throw std::out_of_range(binderStoName<T>());
    return value;
#else
    return getHandlerArgumentValue<T>(std::string(p.data(), p.size()));
#endif
}

template <typename T>
inline T convertPathParameter(std::string_view p)
{
    if constexpr (std::is_same_v<T, int> || std::is_same_v<T, long> ||
                  std::is_same_v<T, long long> ||
                  std::is_same_v<T, unsigned long> ||
                  std::is_same_v<T, unsigned long long>)
    {
        return parseBinderIntegral<T>(p);
    }
    else if constexpr (std::is_same_v<T, float> ||
                       std::is_same_v<T, double> ||
                       std::is_same_v<T, long double>)
    {
        return parseBinderFloating<T>(p);
    }
    else
    {
        // Single owning copy at final handler-argument conversion
        // (specialized string path moves this into the argument).
        return getHandlerArgumentValue<T>(std::string(p.data(), p.size()));
    }
}

class HttpBinderBase
{
  public:
    virtual void handleHttpRequest(
        std::deque<std::string> &pathArguments,
        const HttpRequestPtr &req,
        std::function<void(const HttpResponsePtr &)> &&callback) = 0;
    // Cursor-based entry point: implementations consume arguments by
    // index from the request's routing parameter vector without
    // copying it into a deque. The default implementation preserves
    // compatibility for binders that only override handleHttpRequest.
    virtual void handleHttpRequestCursor(
        const std::vector<std::string> &pathArguments,
        const HttpRequestPtr &req,
        std::function<void(const HttpResponsePtr &)> &&callback)
    {
        std::deque<std::string> dequeArguments(pathArguments.begin(),
                                               pathArguments.end());
        handleHttpRequest(dequeArguments, req, std::move(callback));
    }
    // View-based cursor entry point: captures reference storage owned
    // by the request (path/query strings). The default implementation
    // materializes owning strings for binders that predate views;
    // HttpBinder overrides it to convert views directly.
    virtual void handleHttpRequestCursorView(
        const std::vector<std::string_view> &pathArguments,
        const HttpRequestPtr &req,
        std::function<void(const HttpResponsePtr &)> &&callback)
    {
        std::vector<std::string> owned;
        owned.reserve(pathArguments.size());
        for (const auto &arg : pathArguments)
            owned.emplace_back(arg.data(), arg.size());
        handleHttpRequestCursor(owned, req, std::move(callback));
    }
    virtual size_t paramCount() = 0;
    virtual const std::string &handlerName() const = 0;
    virtual bool isStreamHandler() = 0;

    virtual ~HttpBinderBase()
    {
    }
};

template <typename T>
T &getControllerObj()
{
    static T obj;
    return obj;
}

DROGON_EXPORT void handleException(
    const std::exception &,
    const HttpRequestPtr &,
    std::function<void(const HttpResponsePtr &)> &&);
DROGON_EXPORT void handleBadPathParameter(
    const std::exception &,
    const HttpRequestPtr &,
    std::function<void(const HttpResponsePtr &)> &&);

using HttpBinderBasePtr = std::shared_ptr<HttpBinderBase>;

template <typename FUNCTION>
class HttpBinder : public HttpBinderBase
{
  public:
    using traits = FunctionTraits<FUNCTION>;
    using FunctionType = FUNCTION;

    void handleHttpRequest(
        std::deque<std::string> &pathArguments,
        const HttpRequestPtr &req,
        std::function<void(const HttpResponsePtr &)> &&callback) override
    {
        // Views into the deque elements: conversion inside run()
        // happens synchronously, before the deque is cleared below.
        std::vector<std::string_view> arguments;
        arguments.reserve(pathArguments.size());
        for (const auto &arg : pathArguments)
            arguments.emplace_back(arg.data(), arg.size());
        size_t argumentIndex = 0;
        run(arguments, argumentIndex, req, std::move(callback));
        pathArguments.clear();
    }

    void handleHttpRequestCursor(
        const std::vector<std::string> &pathArguments,
        const HttpRequestPtr &req,
        std::function<void(const HttpResponsePtr &)> &&callback) override
    {
        std::vector<std::string_view> views;
        views.reserve(pathArguments.size());
        for (const auto &arg : pathArguments)
            views.emplace_back(arg.data(), arg.size());
        size_t argumentIndex = 0;
        run(views, argumentIndex, req, std::move(callback));
    }

    void handleHttpRequestCursorView(
        const std::vector<std::string_view> &pathArguments,
        const HttpRequestPtr &req,
        std::function<void(const HttpResponsePtr &)> &&callback) override
    {
        size_t argumentIndex = 0;
        run(pathArguments, argumentIndex, req, std::move(callback));
    }

    size_t paramCount() override
    {
        return traits::arity;
    }

    bool isStreamHandler() override
    {
        return traits::isStreamHandler;
    }

    HttpBinder(FUNCTION &&func) : func_(std::forward<FUNCTION>(func))
    {
        static_assert(traits::isHTTPFunction,
                      "Your API handler function interface is wrong!");
        handlerName_ = DrClassMap::demangle(typeid(FUNCTION).name());
    }

    const std::string &handlerName() const override
    {
        return handlerName_;
    }

    template <bool isClassFunction = traits::isClassFunction,
              bool isDrObjectClass = traits::isDrObjectClass>
    void createHandlerInstance()
    {
        if constexpr (isClassFunction)
        {
            if constexpr (isDrObjectClass)
            {
                auto objPtr = DrClassMap::getSingleInstance<
                    typename traits::class_type>();
                LOG_TRACE << "create handler class object: " << objPtr.get();
            }
            else
            {
                auto &obj = getControllerObj<typename traits::class_type>();
                LOG_TRACE << "create handler class object: " << &obj;
            }
        }
    }

  private:
    FUNCTION func_;
    template <std::size_t Index>
    using nth_argument_type = typename traits::template argument<Index>;

    static const size_t argument_count = traits::arity;
    std::string handlerName_;

    template <typename... Values,
              std::size_t Boundary = argument_count,
              bool isStreamHandler = traits::isStreamHandler,
              bool isCoroutine = traits::isCoroutine>
    void run(const std::vector<std::string_view> &pathArguments,
             size_t &argumentIndex,
             const HttpRequestPtr &req,
             std::function<void(const HttpResponsePtr &)> &&callback,
             Values &&...values)
    {
        if constexpr (sizeof...(Values) < Boundary)
        {
            static_assert(
                BinderArgTypeTraits<
                    nth_argument_type<sizeof...(Values)>>::isValid,
                "your handler argument type must be value type or const left "
                "reference type or right reference type");
            using ValueType = std::remove_cv_t<
                std::remove_reference_t<nth_argument_type<sizeof...(Values)>>>;
            if (argumentIndex < pathArguments.size())
            {
                const std::string_view v = pathArguments[argumentIndex++];
                try
                {
                    if (!v.empty())
                    {
                        auto value = convertPathParameter<ValueType>(v);
                        run(pathArguments,
                            argumentIndex,
                            req,
                            std::move(callback),
                            std::forward<Values>(values)...,
                            std::move(value));
                        return;
                    }
                }
                catch (const std::invalid_argument &e)
                {
                    handleBadPathParameter(e, req, std::move(callback));
                    return;
                }
                catch (const std::out_of_range &e)
                {
                    handleBadPathParameter(e, req, std::move(callback));
                    return;
                }
                catch (const std::exception &e)
                {
                    handleException(e, req, std::move(callback));
                    return;
                }
                catch (...)
                {
                    handleException(std::runtime_error(
                                        "Unknown exception while parsing "
                                        "path parameter"),
                                    req,
                                    std::move(callback));
                    return;
                }
            }
            else
            {
                try
                {
                    auto value = req->as<ValueType>();
                    run(pathArguments,
                        argumentIndex,
                        req,
                        std::move(callback),
                        std::forward<Values>(values)...,
                        std::move(value));
                    return;
                }
                catch (const std::exception &e)
                {
                    handleException(e, req, std::move(callback));
                    return;
                }
                catch (...)
                {
                    handleException(std::runtime_error(
                                        "Unknown exception while converting "
                                        "request body"),
                                    req,
                                    std::move(callback));
                    return;
                }
            }

            run(pathArguments,
                argumentIndex,
                req,
                std::move(callback),
                std::forward<Values>(values)...,
                ValueType());
        }
        else if constexpr (sizeof...(Values) == Boundary)
        {
            if constexpr (!isCoroutine)
            {
                auto answered = std::make_shared<std::atomic<bool>>(false);
                auto guardedCallback =
                    [callback, answered](const HttpResponsePtr &resp) {
                        if (!answered->exchange(true))
                            callback(resp);
                    };
                try
                {
                    if constexpr (isStreamHandler)
                    {
                        callFunction(req,
                                     createRequestStream(req),
                                     guardedCallback,
                                     std::move(values)...);
                    }
                    else
                    {
                        callFunction(req,
                                     guardedCallback,
                                     std::move(values)...);
                    }
                }
                catch (const std::exception &except)
                {
                    if (!answered->exchange(true))
                        handleException(except, req, std::move(callback));
                }
                catch (...)
                {
                    if (!answered->exchange(true))
                    {
                        handleException(std::runtime_error(
                                            "Unknown exception in handler"),
                                        req,
                                        std::move(callback));
                    }
                }
            }
#ifdef __cpp_impl_coroutine
            else
            {
                static_assert(!isStreamHandler);
                auto answered = std::make_shared<std::atomic<bool>>(false);
                std::function<void(const HttpResponsePtr &)> guardedCallback =
                    [callback, answered](const HttpResponsePtr &resp) {
                        if (!answered->exchange(true))
                            callback(resp);
                    };
                [this](HttpRequestPtr req,
                       std::function<void(const HttpResponsePtr &)> callback,
                       Values &&...values) -> AsyncTask {
                    try
                    {
                        if constexpr (std::is_same_v<
                                          AsyncTask,
                                          typename traits::return_type>)
                        {
                            auto cb = callback;
                            callFunction(req, cb, std::move(values)...);
                        }
                        else if constexpr (std::is_same_v<
                                               Task<>,
                                               typename traits::return_type>)
                        {
                            auto cb = callback;
                            co_await callFunction(req,
                                                  cb,
                                                  std::move(values)...);
                        }
                        else if constexpr (std::is_same_v<
                                               Task<HttpResponsePtr>,
                                               typename traits::return_type>)
                        {
                            auto resp =
                                co_await callFunction(req,
                                                      std::move(values)...);
                            callback(std::move(resp));
                        }
                    }
                    catch (const std::exception &except)
                    {
                        handleException(except, req, std::move(callback));
                    }
                    catch (...)
                    {
                        handleException(std::runtime_error(
                                            "Unknown exception in handler"),
                                        req,
                                        std::move(callback));
                    }
                    co_return;
                }(req, std::move(guardedCallback), std::move(values)...);
            }
#endif
        }
    }

    template <typename... Values,
              bool isClassFunction = traits::isClassFunction,
              bool isDrObjectClass = traits::isDrObjectClass,
              bool isNormal = std::is_same_v<typename traits::first_param_type,
                                             HttpRequestPtr>>
    typename traits::return_type callFunction(const HttpRequestPtr &req,
                                              Values &&...values)
    {
        if constexpr (isNormal)
        {
            if constexpr (isClassFunction)
            {
                if constexpr (!isDrObjectClass)
                {
                    static auto &obj =
                        getControllerObj<typename traits::class_type>();
                    return (obj.*func_)(req, std::move(values)...);
                }
                else
                {
                    static auto objPtr = DrClassMap::getSingleInstance<
                        typename traits::class_type>();
                    return (*objPtr.*func_)(req, std::move(values)...);
                }
            }
            else
            {
                return func_(req, std::move(values)...);
            }
        }
        else
        {
            if constexpr (isClassFunction)
            {
                if constexpr (!isDrObjectClass)
                {
                    static auto &obj =
                        getControllerObj<typename traits::class_type>();
                    return (obj.*func_)((*req), std::move(values)...);
                }
                else
                {
                    static auto objPtr = DrClassMap::getSingleInstance<
                        typename traits::class_type>();
                    return (*objPtr.*func_)((*req), std::move(values)...);
                }
            }
            else
            {
                return func_((*req), std::move(values)...);
            }
        }
    }
};

}
}
