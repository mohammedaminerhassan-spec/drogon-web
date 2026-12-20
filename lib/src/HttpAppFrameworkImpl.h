#pragma once

#include <drogon/HttpAppFramework.h>
#include <drogon/config.h>
#include <drogon/JsonValue.h>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#include "SessionManager.h"
#include "drogon/utils/Utilities.h"
#include "impl_forwards.h"
#include <ultrantor/utils/BoundedWorkerPool.h>

namespace ultrantor
{
class EventLoopThreadPool;
}

namespace drogon
{
HttpResponsePtr defaultErrorHandler(HttpStatusCode code,
                                    const HttpRequestPtr &req);
void defaultExceptionHandler(const std::exception &,
                             const HttpRequestPtr &,
                             std::function<void(const HttpResponsePtr &)> &&);

struct InitBeforeMainFunction
{
    explicit InitBeforeMainFunction(const std::function<void()> &func)
    {
        func();
    }
};

class HttpAppFrameworkImpl final : public HttpAppFramework
{
  public:
    HttpAppFrameworkImpl();

    const JsonValue &getCustomConfig() const override
    {
        return jsonConfig_["custom_config"];
    }

    PluginBase *getPlugin(const std::string &name) override;
    std::shared_ptr<PluginBase> getSharedPlugin(
        const std::string &name) override;
    void addPlugins(const JsonValue &configs) override;
    void addPlugin(const std::string &name,
                   const std::vector<std::string> &dependencies,
                   const JsonValue &config) override;
    HttpAppFramework &addListener(
        const std::string &ip,
        uint16_t port,
        bool useSSL,
        const std::string &certFile,
        const std::string &keyFile,
        const std::vector<std::pair<std::string, std::string>> &sslConfCmds)
        override;
    HttpAppFramework &setThreadNum(size_t threadNum) override;

    size_t getThreadNum() const override
    {
        return threadNum_;
    }

    HttpAppFramework &setAsyncHandlerPool(size_t workerThreads,
                                          size_t queueCapacity = 4096) override;

    ultrantor::BoundedWorkerPool *asyncHandlerPool() const noexcept
    {
        return asyncHandlerPool_.get();
    }

    HttpAppFramework &setSSLConfigCommands(
        const std::vector<std::pair<std::string, std::string>> &sslConfCmds)
        override;
    HttpAppFramework &setSSLFiles(const std::string &certPath,
                                  const std::string &keyPath) override;

    HttpAppFramework &reloadSSLFiles() override;

    void run() override;
    HttpAppFramework &registerWebSocketController(
        const std::string &pathName,
        const std::string &ctrlName,
        const std::vector<internal::HttpConstraint> &constraints) override;
    HttpAppFramework &registerWebSocketControllerRegex(
        const std::string &regExp,
        const std::string &ctrlName,
        const std::vector<internal::HttpConstraint> &constraints) override;
    HttpAppFramework &registerHttpSimpleController(
        const std::string &pathName,
        const std::string &ctrlName,
        const std::vector<internal::HttpConstraint> &constraints) override;

    HttpAppFramework &setCustom404Page(const HttpResponsePtr &resp,
                                       bool set404) override
    {
        if (set404)
        {
            resp->setStatusCode(k404NotFound);
        }
        custom404_ = resp;
        return *this;
    }

    HttpAppFramework &setCustomErrorHandler(
        std::function<HttpResponsePtr(HttpStatusCode,
                                      const HttpRequestPtr &req)>
            &&resp_generator) override;

    const HttpResponsePtr &getCustom404Page();

    void forward(const HttpRequestPtr &req,
                 std::function<void(const HttpResponsePtr &)> &&callback,
                 const std::string &hostString,
                 double timeout) override;

    void forward(const HttpRequestImplPtr &req,
                 std::function<void(const HttpResponsePtr &)> &&callback,
                 const std::string &hostString,
                 double timeout = 0);

    HttpAppFramework &registerBeginningAdvice(
        const std::function<void()> &advice) override
    {
        beginningAdvices_.emplace_back(advice);
        return *this;
    }

    HttpAppFramework &registerNewConnectionAdvice(
        const std::function<bool(const ultrantor::InetAddress &,
                                 const ultrantor::InetAddress &)> &advice)
        override;

    HttpAppFramework &registerHttpResponseCreationAdvice(
        const std::function<void(const HttpResponsePtr &)> &advice) override;

    HttpAppFramework &registerSyncAdvice(
        const std::function<HttpResponsePtr(const HttpRequestPtr &)> &advice)
        override;

    HttpAppFramework &registerPreRoutingAdvice(
        const std::function<void(const HttpRequestPtr &,
                                 AdviceCallback &&,
                                 AdviceChainCallback &&)> &advice) override;

    HttpAppFramework &registerPostRoutingAdvice(
        const std::function<void(const HttpRequestPtr &,
                                 AdviceCallback &&,
                                 AdviceChainCallback &&)> &advice) override;

    HttpAppFramework &registerPreHandlingAdvice(
        const std::function<void(const HttpRequestPtr &,
                                 AdviceCallback &&,
                                 AdviceChainCallback &&)> &advice) override;

    HttpAppFramework &registerPreRoutingAdvice(
        const std::function<void(const HttpRequestPtr &)> &advice) override;

    HttpAppFramework &registerPostRoutingAdvice(
        const std::function<void(const HttpRequestPtr &)> &advice) override;

    HttpAppFramework &registerPreHandlingAdvice(
        const std::function<void(const HttpRequestPtr &)> &advice) override;

    HttpAppFramework &registerPostHandlingAdvice(
        const std::function<void(const HttpRequestPtr &,
                                 const HttpResponsePtr &)> &advice) override;

    HttpAppFramework &registerPreSendingAdvice(
        const std::function<void(const HttpRequestPtr &,
                                 const HttpResponsePtr &)> &advice) override;

    HttpAppFramework &setDefaultHandler(DefaultHandler handler) override;

    HttpAppFramework &setupFileLogger() override;

    HttpAppFramework &enableSession(
        const size_t timeout,
        Cookie::SameSite sameSite = Cookie::SameSite::kLax,
        const std::string &cookieKey = "JSESSIONID",
        int maxAge = -1,
        SessionManager::IdGeneratorCallback idGeneratorCallback = nullptr,
        bool forceSecureCookie = false) override
    {
        useSession_ = true;
        sessionTimeout_ = timeout;
        sessionSameSite_ = sameSite;
        sessionCookieKey_ = cookieKey;
        sessionMaxAge_ = maxAge;
        sessionForceSecure_ = forceSecureCookie;
        return setSessionIdGenerator(idGeneratorCallback);
    }

    HttpAppFramework &setSessionIdGenerator(
        SessionManager::IdGeneratorCallback idGeneratorCallback = nullptr)
    {
        sessionIdGeneratorCallback_ =
            idGeneratorCallback
                ? idGeneratorCallback
                : []() { return utils::getSecureTokenHex(16); };
        return *this;
    }

    HttpAppFramework &disableSession() override
    {
        useSession_ = false;
        return *this;
    }

    HttpAppFramework &registerSessionStartAdvice(
        const AdviceStartSessionCallback &advice) override
    {
        sessionStartAdvices_.emplace_back(advice);
        return *this;
    }

    HttpAppFramework &registerSessionDestroyAdvice(
        const AdviceDestroySessionCallback &advice) override
    {
        sessionDestroyAdvices_.emplace_back(advice);
        return *this;
    }

    const std::string &getDocumentRoot() const override
    {
        return rootPath_;
    }

    HttpAppFramework &setDocumentRoot(const std::string &rootPath) override
    {
        rootPath_ = rootPath;
        return *this;
    }

    HttpAppFramework &setStaticFileHeaders(
        const std::vector<std::pair<std::string, std::string>> &headers)
        override;

    HttpAppFramework &addALocation(
        const std::string &uriPrefix,
        const std::string &defaultContentType,
        const std::string &alias,
        bool isCaseSensitive,
        bool allowAll,
        bool isRecursive,
        const std::vector<std::string> &middlewareNames) override;

    const std::string &getUploadPath() const override
    {
        return uploadPath_;
    }

    const std::shared_ptr<ultrantor::Resolver> &getResolver() const override
    {
        static auto resolver = ultrantor::Resolver::newResolver(getLoop());
        return resolver;
    }

    HttpAppFramework &setUploadPath(const std::string &uploadPath) override;
    HttpAppFramework &setFileTypes(
        const std::vector<std::string> &types) override;
#if !defined(_WIN32) && !TARGET_OS_IOS
    HttpAppFramework &enableDynamicViewsLoading(
        const std::vector<std::string> &libPaths,
        const std::string &outputPath) override;
#endif
    HttpAppFramework &setMaxConnectionNum(size_t maxConnections) override;
    HttpAppFramework &setMaxConnectionNumPerIP(
        size_t maxConnectionsPerIP) override;
    HttpAppFramework &loadConfigFile(const std::string &fileName) noexcept(
        false) override;
    HttpAppFramework &loadConfigJson(const JsonValue &data) noexcept(
        false) override;
    HttpAppFramework &loadConfigJson(JsonValue &&data) noexcept(
        false) override;

    HttpAppFramework &enableRunAsDaemon() override
    {
        runAsDaemon_ = true;
        return *this;
    }

    HttpAppFramework &disableSigtermHandling() override
    {
        handleSigterm_ = false;
        return *this;
    }

    HttpAppFramework &enableRelaunchOnError() override
    {
        relaunchOnError_ = true;
        return *this;
    }

    HttpAppFramework &setLogPath(const std::string &logPath,
                                 const std::string &logfileBaseName,
                                 size_t logfileSize,
                                 size_t maxFiles,
                                 bool useSpdlog) override;
    HttpAppFramework &setLogLevel(ultrantor::Logger::LogLevel level) override;
    HttpAppFramework &setLogLocalTime(bool on) override;

    HttpAppFramework &enableSendfile(bool sendFile) override
    {
        useSendfile_ = sendFile;
        return *this;
    }

    HttpAppFramework &enableGzip(bool useGzip) override
    {
        useGzip_ = useGzip;
        return *this;
    }

    bool isGzipEnabled() const override
    {
        return useGzip_;
    }

    HttpAppFramework &enableBrotli(bool useBrotli) override
    {
        useBrotli_ = useBrotli;
        return *this;
    }

    bool isBrotliEnabled() const override
    {
        return useBrotli_;
    }

    HttpAppFramework &enableZstd(bool useZstd) override
    {
        useZstd_ = useZstd;
        return *this;
    }

    bool isZstdEnabled() const override
    {
        return useZstd_;
    }

    HttpAppFramework &setStaticFilesCacheTime(int cacheTime) override;
    int staticFilesCacheTime() const override;

    HttpAppFramework &setIdleConnectionTimeout(size_t timeout) override
    {
        idleConnectionTimeout_ = timeout;
        return *this;
    }

    size_t getIdleConnectionTimeout() const
    {
        return idleConnectionTimeout_;
    }

    HttpAppFramework &setRequestDeadlineTimeout(size_t timeout) override
    {
        requestDeadlineTimeout_ = timeout;
        return *this;
    }

    size_t getRequestDeadlineTimeout() const
    {
        return requestDeadlineTimeout_;
    }

    HttpAppFramework &setKeepaliveRequestsNumber(const size_t number) override
    {
        keepaliveRequestsNumber_ = number;
        return *this;
    }

    HttpAppFramework &setPipeliningRequestsNumber(const size_t number) override
    {
        pipeliningRequestsNumber_ = number;
        return *this;
    }

    HttpAppFramework &setGzipStatic(bool useGzipStatic) override;
    HttpAppFramework &setBrStatic(bool useGzipStatic) override;

    HttpAppFramework &setClientMaxBodySize(size_t maxSize) override
    {
        clientMaxBodySize_ = maxSize;
        return *this;
    }

    HttpAppFramework &setClientMaxHeaderSectionSize(size_t maxSize) override
    {
        clientMaxHeaderSectionSize_ = maxSize ? maxSize : 64 * 1024;
        return *this;
    }

    HttpAppFramework &setClientMaxHeaderCount(size_t maxCount) override
    {
        clientMaxHeaderCount_ = maxCount ? maxCount : 100;
        return *this;
    }

    HttpAppFramework &setClientMaxMemoryBodySize(size_t maxSize) override
    {
        clientMaxMemoryBodySize_ = maxSize;
        return *this;
    }

    HttpAppFramework &setClientMaxWebSocketMessageSize(size_t maxSize) override
    {
        clientMaxWebSocketMessageSize_ = maxSize;
        return *this;
    }

    HttpAppFramework &setHomePage(const std::string &homePageFile) override
    {
        homePageFile_ = homePageFile;
        return *this;
    }

    const std::string &getHomePage() const override
    {
        return homePageFile_;
    }

    HttpAppFramework &setTermSignalHandler(
        const std::function<void()> &handler) override
    {
        termSignalHandler_ = handler;
        return *this;
    }

    const std::function<void()> &getTermSignalHandler() const
    {
        return termSignalHandler_;
    }

    HttpAppFramework &setIntSignalHandler(
        const std::function<void()> &handler) override
    {
        intSignalHandler_ = handler;
        return *this;
    }

    const std::function<void()> &getIntSignalHandler() const
    {
        return intSignalHandler_;
    }

    HttpAppFramework &setImplicitPageEnable(bool useImplicitPage) override;
    bool isImplicitPageEnabled() const override;
    HttpAppFramework &setImplicitPage(
        const std::string &implicitPageFile) override;
    const std::string &getImplicitPage() const override;

    size_t getClientMaxBodySize() const
    {
        return clientMaxBodySize_;
    }

    size_t getClientMaxHeaderSectionSize() const
    {
        return clientMaxHeaderSectionSize_;
    }

    size_t getClientMaxHeaderCount() const
    {
        return clientMaxHeaderCount_;
    }

    size_t getClientMaxMemoryBodySize() const
    {
        return clientMaxMemoryBodySize_;
    }

    size_t getClientMaxWebSocketMessageSize() const
    {
        return clientMaxWebSocketMessageSize_;
    }

    std::vector<HttpHandlerInfo> getHandlersInfo() const override;

    size_t keepaliveRequestsNumber() const
    {
        return keepaliveRequestsNumber_;
    }

    size_t pipeliningRequestsNumber() const
    {
        return pipeliningRequestsNumber_;
    }

    ~HttpAppFrameworkImpl() noexcept override;

    bool isRunning() override
    {
        return running_;
    }

    HttpAppFramework &setJsonParserStackLimit(size_t limit) noexcept override
    {
        jsonStackLimit_ = limit;
        return *this;
    }

    size_t getJsonParserStackLimit() const noexcept override
    {
        return jsonStackLimit_;
    }

    HttpAppFramework &setUnicodeEscapingInJson(bool enable) noexcept override
    {
        usingUnicodeEscaping_ = enable;
        return *this;
    }

    bool isUnicodeEscapingUsedInJson() const noexcept override
    {
        return usingUnicodeEscaping_;
    }

    HttpAppFramework &setFloatPrecisionInJson(
        unsigned int precision,
        const std::string &precisionType) noexcept override
    {
        floatPrecisionInJson_ = std::make_pair(precision, precisionType);
        return *this;
    }

    const std::pair<unsigned int, std::string> &getFloatPrecisionInJson()
        const noexcept override
    {
        return floatPrecisionInJson_;
    }

    ultrantor::EventLoop *getLoop() const override;

    ultrantor::EventLoop *getIOLoop(size_t id) const override;

    void quit() override;

    HttpAppFramework &setServerHeaderField(const std::string &server) override
    {
        assert(!running_);
        // Runtime check (not assert): a CR/LF here would be injected into
        // every response's headers. Reject instead of corrupting output.
        if (server.find_first_of("\r\n") != std::string::npos)
        {
            LOG_ERROR << "Invalid characters (CR/LF) in server header field, "
                         "ignored";
            return *this;
        }
        serverHeader_ = "server: " + server + "\r\n";
        return *this;
    }

    HttpAppFramework &enableServerHeader(bool flag) override
    {
        enableServerHeader_ = flag;
        return *this;
    }

    HttpAppFramework &enableDateHeader(bool flag) override
    {
        enableDateHeader_ = flag;
        return *this;
    }

    bool sendServerHeader() const
    {
        return enableServerHeader_;
    }

    bool sendDateHeader() const
    {
        return enableDateHeader_;
    }

    const std::string &getServerHeaderString() const
    {
        return serverHeader_;
    }

    orm::DbClientPtr getDbClient(const std::string &name) override;
    orm::DbClientPtr getFastDbClient(const std::string &name) override;
    bool hasDbClient(const std::string &name) const override;
    bool hasFastDbClient(const std::string &name) const override;

    HttpAppFramework &createDbClient(const std::string &dbType,
                                     const std::string &host,
                                     unsigned short port,
                                     const std::string &databaseName,
                                     const std::string &userName,
                                     const std::string &password,
                                     size_t connectionNum,
                                     const std::string &filename,
                                     const std::string &name,
                                     bool isFast,
                                     const std::string &characterSet,
                                     double timeout,
                                     bool autoBatch) override;
    void addDbClient(const std::string &dbType,
                     const std::string &host,
                     unsigned short port,
                     const std::string &databaseName,
                     const std::string &userName,
                     const std::string &password,
                     size_t connectionNum,
                     const std::string &filename,
                     const std::string &name,
                     bool isFast,
                     const std::string &characterSet,
                     double timeout,
                     bool autoBatch,
                     std::unordered_map<std::string, std::string> options,
                     std::vector<std::string> initializationQueries,
                     double reconnectInterval = 1.0);
    HttpAppFramework &addDbClient(const orm::DbConfig &config) override;

    HttpAppFramework &createRedisClient(const std::string &ip,
                                        unsigned short port,
                                        const std::string &name,
                                        const std::string &password,
                                        size_t connectionNum,
                                        bool isFast,
                                        double timeout,
                                        unsigned int db,
                                        const std::string &username) override;
    nosql::RedisClientPtr getRedisClient(const std::string &name) override;
    nosql::RedisClientPtr getFastRedisClient(const std::string &name) override;
    bool hasRedisClient(const std::string &name) const override;
    std::vector<ultrantor::InetAddress> getListeners() const override;

    inline static HttpAppFrameworkImpl &instance()
    {
        static HttpAppFrameworkImpl instance;
        return instance;
    }

    bool useSendfile() const
    {
        return useSendfile_;
    }

    bool supportSSL() const override
    {
        return ultrantor::utils::tlsBackend() != "None";
    }

    size_t getCurrentThreadIndex() const override
    {
        auto *loop = ultrantor::EventLoop::getEventLoopOfCurrentThread();
        if (loop)
        {
            return loop->index();
        }
        return (std::numeric_limits<size_t>::max)();
    }

    bool areAllDbClientsAvailable() const noexcept override;
    const std::function<HttpResponsePtr(HttpStatusCode,
                                        const HttpRequestPtr &req)> &
    getCustomErrorHandler() const override;

    bool isUsingCustomErrorHandler() const
    {
        return usingCustomErrorHandler_;
    }

    void enableReusePort(bool enable) override
    {
        reusePort_ = enable;
    }

    bool reusePort() const override
    {
        return reusePort_;
    }

    HttpAppFramework &setExceptionHandler(ExceptionHandler handler) override
    {
        exceptionHandler_ = std::move(handler);
        return *this;
    }

    const ExceptionHandler &getExceptionHandler() const override
    {
        return exceptionHandler_;
    }

    HttpAppFramework &enableCompressedRequest(bool enable) override
    {
        enableCompressedRequest_ = enable;
        return *this;
    }

    bool isCompressedRequestEnabled() const override
    {
        return enableCompressedRequest_;
    }

    HttpAppFramework &registerCustomExtensionMime(
        const std::string &ext,
        const std::string &mime) override;
    int64_t getConnectionCount() const override;
    void findSessionForRequest(const HttpRequestImplPtr &req);
    HttpResponsePtr handleSessionForResponse(const HttpRequestImplPtr &req,
                                             const HttpResponsePtr &resp);

    HttpAppFramework &setBeforeListenSockOptCallback(
        std::function<void(int)> cb) override;
    HttpAppFramework &setAfterAcceptSockOptCallback(
        std::function<void(int)> cb) override;
    HttpAppFramework &setConnectionCallback(
        std::function<void(const ultrantor::TcpConnectionPtr &)> cb) override;

    HttpAppFramework &enableRequestStream(bool enable) override;
    bool isRequestStreamEnabled() const override;

    HttpAppFramework &setHttp2Enabled(bool enabled) override;
    bool isHttp2Enabled() const override;
    HttpAppFramework &setHttp2MaxConcurrentStreams(size_t maxStreams) override;
    size_t getHttp2MaxConcurrentStreams() const
    {
        return http2MaxConcurrentStreams_;
    }
    HttpAppFramework &setHttp2MaxRetainedBytes(
        size_t maxRetainedBytes) override;
    size_t getHttp2MaxRetainedBytes() const
    {
        return http2MaxRetainedBytes_;
    }
    HttpAppFramework &setWebSocketPermessageDeflateEnabled(
        bool enabled) override;
    bool isWebSocketPermessageDeflateEnabled() const override;
    HttpAppFramework &setWebSocketAllowedOrigins(
        std::vector<std::string> origins) override;
    const std::vector<std::string> &getWebSocketAllowedOrigins() const override
    {
        return webSocketAllowedOrigins_;
    }
    HttpAppFramework &setRejectMissingWebSocketOrigin(
        bool reject) override;
    bool isRejectMissingWebSocketOrigin() const override;

  private:
    void drainRequests();
    void stopListeners();
    void finishShutdown();

    void registerHttpController(const std::string &pathPattern,
                                const internal::HttpBinderBasePtr &binder,
                                const std::vector<HttpMethod> &validMethods,
                                const std::vector<std::string> &middlewareNames,
                                const std::string &handlerName) override;
    void registerHttpControllerViaRegex(
        const std::string &regExp,
        const internal::HttpBinderBasePtr &binder,
        const std::vector<HttpMethod> &validMethods,
        const std::vector<std::string> &middlewareNames,
        const std::string &handlerName) override;
    size_t sessionTimeout_{0};
    Cookie::SameSite sessionSameSite_{Cookie::SameSite::kLax};
    bool sessionForceSecure_{false};
    std::string sessionCookieKey_{"JSESSIONID"};
    int sessionMaxAge_{-1};
    size_t idleConnectionTimeout_{60};
    size_t requestDeadlineTimeout_{60};
    bool useSession_{false};
    std::string serverHeader_{"server: drogon/" + drogon::getVersion() +
                              "\r\n"};

    std::unique_ptr<ListenerManager> listenerManagerPtr_;
    std::unique_ptr<PluginsManager> pluginsManagerPtr_;
    std::unique_ptr<orm::DbClientManager> dbClientManagerPtr_;
    std::unique_ptr<nosql::RedisClientManager> redisClientManagerPtr_;

    std::string rootPath_{"./"};
    std::string uploadPath_;
    std::atomic_bool running_{false};
    std::atomic_bool routersInit_{false};

    size_t threadNum_{1};
    std::unique_ptr<ultrantor::EventLoopThreadPool> ioLoopThreadPool_;
    std::unique_ptr<ultrantor::BoundedWorkerPool> asyncHandlerPool_;
    std::thread listenerShutdownThread_;

#if !defined(_WIN32) && !TARGET_OS_IOS
    std::vector<std::string> libFilePaths_;
    std::string libFileOutputPath_;
    std::unique_ptr<SharedLibManager> sharedLibManagerPtr_;
    bool devHotReloadEnabled_{false};
    std::vector<std::string> devHotReloadDirs_;
    double devHotReloadDebounceSeconds_{0.5};
    void applyDevHotReloadConfig();
#endif

    std::vector<std::pair<std::string, std::string>> sslConfCmds_;
    std::string sslCertPath_;
    std::string sslKeyPath_;

    bool runAsDaemon_{false};
    bool handleSigterm_{true};
    bool relaunchOnError_{false};
    bool logWithSpdlog_{false};
    std::string logPath_;
    std::string logfileBaseName_;
    size_t logfileSize_{100000000};
    size_t logfileMaxNum_{0};
    size_t keepaliveRequestsNumber_{0};
    size_t pipeliningRequestsNumber_{0};
    size_t jsonStackLimit_{1000};
    bool useSendfile_{true};
    bool useGzip_{true};
    bool useBrotli_{false};
    bool useZstd_{false};
    bool usingUnicodeEscaping_{true};
    std::pair<unsigned int, std::string> floatPrecisionInJson_{0,
                                                               "significant"};
    bool usingCustomErrorHandler_{false};
    size_t clientMaxBodySize_{1024 * 1024};
    size_t clientMaxHeaderSectionSize_{64 * 1024};
    size_t clientMaxHeaderCount_{100};
    size_t clientMaxMemoryBodySize_{64 * 1024};
    size_t clientMaxWebSocketMessageSize_{128 * 1024};
    std::string homePageFile_{"index.html"};
    std::function<void()> termSignalHandler_{[]() { app().quit(); }};
    std::function<void()> intSignalHandler_{[]() { app().quit(); }};
    std::unique_ptr<SessionManager> sessionManagerPtr_;
    std::vector<AdviceStartSessionCallback> sessionStartAdvices_;
    std::vector<AdviceDestroySessionCallback> sessionDestroyAdvices_;
    SessionManager::IdGeneratorCallback sessionIdGeneratorCallback_;
    std::shared_ptr<ultrantor::AsyncFileLogger> asyncFileLoggerPtr_;
    JsonValue jsonConfig_;
    JsonValue jsonRuntimeConfig_;
    HttpResponsePtr custom404_;
    std::function<HttpResponsePtr(HttpStatusCode, const HttpRequestPtr &req)>
        customErrorHandler_ = &defaultErrorHandler;
    static InitBeforeMainFunction initFirst_;
    bool enableServerHeader_{true};
    bool enableDateHeader_{true};
    bool reusePort_{false};
    std::vector<std::function<void()>> beginningAdvices_;

    ExceptionHandler exceptionHandler_{defaultExceptionHandler};
    bool enableCompressedRequest_{false};

    bool enableRequestStream_{false};
    bool http2Enabled_{false};
    size_t http2MaxConcurrentStreams_{100};
    size_t http2MaxRetainedBytes_{0};
    bool webSocketPermessageDeflateEnabled_{false};
    std::vector<std::string> webSocketAllowedOrigins_;
    bool rejectMissingWebSocketOrigin_{false};
};

}
