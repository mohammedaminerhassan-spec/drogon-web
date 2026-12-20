#include <drogon/ai/LlmGateway.h>

#include <drogon/HttpClient.h>
#include <drogon/Sse.h>
#include <drogon/utils/Utilities.h>
#include <ultrantor/utils/ConcurrentTaskQueue.h>
#include <ultrantor/utils/Logger.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <random>
#include <thread>
#include <utility>

namespace drogon
{
namespace ai
{
namespace
{
constexpr size_t kMaxErrorExcerpt = 512;
constexpr double kMaxRetryDelaySeconds = 5.0;

std::string excerpt(std::string_view body)
{
    if (body.size() > kMaxErrorExcerpt)
    {
        body = body.substr(0, kMaxErrorExcerpt);
    }
    return std::string(body);
}

const char *providerName(LlmProvider provider)
{
    switch (provider)
    {
        case LlmProvider::OpenAI:
            return "OpenAI";
        case LlmProvider::Anthropic:
            return "Anthropic";
        case LlmProvider::Gemini:
            return "Gemini";
    }
    return "unknown";
}

LlmException llmError(LlmErrorCode code,
                      LlmProvider provider,
                      const std::string &detail,
                      int httpStatus = 0)
{
    return LlmException(code,
                        std::string(providerName(provider)) + ": " + detail,
                        httpStatus);
}

LlmException transportError(ReqResult res, LlmProvider provider)
{
    auto msg = std::string(to_string_view(res));
    switch (res)
    {
        case ReqResult::Timeout:
            return llmError(LlmErrorCode::kTimeout, provider, msg);
        case ReqResult::NetworkFailure:
        case ReqResult::BadServerAddress:
        case ReqResult::HandshakeError:
        case ReqResult::InvalidCertificate:
        case ReqResult::EncryptionFailure:
            return llmError(LlmErrorCode::kConnection, provider, msg);
        case ReqResult::BadResponse:
            return llmError(LlmErrorCode::kServerError, provider, msg);
        default:
            return llmError(LlmErrorCode::kUnknown, provider, msg);
    }
}

void invokeChat(const ChatCallback &cb, const ChatResponse &response)
{
    if (!cb)
    {
        return;
    }
    try
    {
        cb(response);
    }
    catch (const std::exception &e)
    {
        LOG_ERROR << "LLM result callback threw: " << e.what();
    }
    catch (...)
    {
        LOG_ERROR << "LLM result callback threw unknown exception";
    }
}

void invokeLlmError(const LlmExceptionCallback &cb, const LlmException &e)
{
    if (!cb)
    {
        return;
    }
    try
    {
        cb(e);
    }
    catch (const std::exception &err)
    {
        LOG_ERROR << "LLM exception callback threw: " << err.what();
    }
    catch (...)
    {
        LOG_ERROR << "LLM exception callback threw unknown exception";
    }
}

std::string jsonText(const JsonValue &value)
{
    JsonValueWriteOptions options;
    options.emitUTF8 = true;
    return value.toJsonString(options);
}

std::string stringField(const JsonValue &object, const char *key)
{
    if (object.isObject() && object.isMember(key) &&
        object[key].isString())
    {
        return object[key].asString();
    }
    return {};
}

int64_t intField(const JsonValue &object, const char *key, int64_t fallback = 0)
{
    if (object.isObject() && object.isMember(key) &&
        object[key].isIntegral())
    {
        return object[key].asInt64();
    }
    return fallback;
}

JsonValue parseJsonOrString(std::string_view text)
{
    JsonValue value;
    if (JsonValue::tryParse(text, value))
    {
        return value;
    }
    return JsonValue(std::string(text));
}

JsonValue objectOrEmptySchema(const JsonValue &value)
{
    if (value.isObject())
    {
        return value;
    }
    JsonValue schema(JsonValue::Type::Object);
    schema.insertOrAssign("type", JsonValue("object"));
    schema.insertOrAssign("properties",
                          JsonValue(JsonValue::Type::Object));
    return schema;
}

JsonValue wrapValueObject(const JsonValue &value)
{
    if (value.isObject())
    {
        return value;
    }
    JsonValue wrapper(JsonValue::Type::Object);
    wrapper.insertOrAssign("value", value);
    return wrapper;
}

void mergeExtra(JsonValue &body, const JsonValue &extra)
{
    if (!extra.isObject())
    {
        return;
    }
    for (const auto &member : extra.members())
    {
        body.insertOrAssign(member.first, member.second);
    }
}

bool hasControlChar(const std::string &s)
{
    for (unsigned char c : s)
    {
        if (c < 0x20 || c == 0x7f)
        {
            return true;
        }
    }
    return false;
}

// Computes the jittered exponential backoff for a retry attempt.
// The delay is returned instead of slept: callers schedule the retry
// on a timer so the small fixed worker pool of the task queue is not
// blocked while waiting (a provider 429/5xx storm would otherwise
// park every worker for seconds per attempt).
double backoffDelaySeconds(const LlmClientOptions &options, int attempt)
{
    double base = options.retryBaseDelaySeconds;
    if (!(base > 0) || !std::isfinite(base))
    {
        base = 0.2;
    }
    double delay = base * std::pow(2.0, static_cast<double>(attempt));
    thread_local std::mt19937 rng{std::random_device{}()};
    std::uniform_real_distribution<double> distribution(0.5, 1.5);
    delay *= distribution(rng);
    if (delay > kMaxRetryDelaySeconds)
    {
        delay = kMaxRetryDelaySeconds;
    }
    if (delay < 0.0)
    {
        delay = 0.0;
    }
    return delay;
}

struct BuiltRequest
{
    std::string path;
    JsonValue body;
    std::vector<std::pair<std::string, std::string>> query;
};

struct StreamAccum
{
    std::string content;
    std::map<int, ToolCall> tools;
    std::vector<ToolCall> toolList;
    std::map<int, size_t> blockToTool;
    std::map<int, std::string> fragments;
    std::string finish;
    LlmUsage usage;
    std::string id;
    std::string model;
    ChatResponse geminiResponse;
    size_t accumulatedBytes{0};
    bool overCap{false};
};

class ProviderBase : public LlmClient,
                     public std::enable_shared_from_this<ProviderBase>
{
  public:
    ProviderBase(LlmProvider provider,
                 LlmClientOptions options,
                 const std::string &defaultBaseUrl)
        : provider_(provider),
          options_(std::move(options)),
          breaker_(options_.circuitBreaker)
    {
        if (options_.baseUrl.empty())
        {
            options_.baseUrl = defaultBaseUrl;
        }
        if (!std::isfinite(options_.timeout) || options_.timeout <= 0)
        {
            throw llmError(LlmErrorCode::kInvalidArgument, provider_,
                           "timeout must be positive");
        }
        if (options_.maxRetries < 0)
        {
            options_.maxRetries = 0;
        }
        if (options_.maxRetries > 10)
        {
            options_.maxRetries = 10;
        }
        const std::string &base = options_.baseUrl;
        size_t schemeLen = 0;
        auto prefixIs = [&](const char *prefix) {
            const size_t n = std::strlen(prefix);
            if (base.size() < n)
            {
                return false;
            }
            for (size_t i = 0; i < n; ++i)
            {
                if (std::tolower(static_cast<unsigned char>(base[i])) !=
                    prefix[i])
                {
                    return false;
                }
            }
            return true;
        };
        if (prefixIs("https://"))
        {
            schemeLen = 8;
        }
        else if (prefixIs("http://"))
        {
            schemeLen = 7;
        }
        else
        {
            throw llmError(LlmErrorCode::kInvalidArgument, provider_,
                           "baseUrl must start with http:// or https://");
        }
        const size_t pathStart = base.find('/', schemeLen);
        origin_ = base.substr(0, pathStart);
        prefix_ = pathStart == std::string::npos
                      ? std::string{}
                      : base.substr(pathStart);
        while (prefix_.size() > 1 && prefix_.back() == '/')
        {
            prefix_.pop_back();
        }
        if (prefix_ == "/")
        {
            prefix_.clear();
        }
        const std::string authority = origin_.substr(schemeLen);
        if (authority.empty() ||
            authority.find_first_of("?#@") != std::string::npos)
        {
            throw llmError(LlmErrorCode::kInvalidArgument, provider_,
                           "baseUrl must have an authority without "
                           "userinfo, query or fragment");
        }
        if (hasControlChar(options_.apiKey))
        {
            throw llmError(LlmErrorCode::kInvalidArgument, provider_,
                           "invalid API key");
        }
        try
        {
            http_ = HttpClient::newHttpClient(origin_,
                                              options_.loop,
                                              options_.validateCert);
        }
        catch (const std::exception &e)
        {
            throw llmError(LlmErrorCode::kConnection, provider_,
                           std::string("failed to create HTTP client: ") +
                               e.what());
        }
        for (const auto &[field, value] : options_.headers)
        {
            http_->addHeader(field, value);
        }
        if (options_.maxResponseBytes > 0)
        {
            http_->setMaxResponseBodySize(options_.maxResponseBytes);
        }
        taskQueue_ = std::make_shared<ultrantor::ConcurrentTaskQueue>(
            4, "llm-client");
    }

    void setTaskQueue(
        std::shared_ptr<ultrantor::ConcurrentTaskQueue> queue) override
    {
        if (queue)
            taskQueue_ = std::move(queue);
    }

    LlmProvider provider() const noexcept override
    {
        return provider_;
    }

    void chat(const ChatRequest &request,
              ChatCallback &&resultCallback,
              LlmExceptionCallback &&exceptionCallback) override
    {
        auto self = shared_from_this();
        auto queue = taskQueue_;
        try
        {
            if (!queue)
            {
                throw llmError(LlmErrorCode::kInternalError, provider_,
                               "no task queue available");
            }
            std::function<void()> task =
                [self, queue, request,
                 resultCallback = std::move(resultCallback),
                 exceptionCallback =
                     std::move(exceptionCallback)]() mutable {
                    self->runChatWithRetries(request, 0,
                                             std::move(resultCallback),
                                             std::move(exceptionCallback));
                };
            queue->runTaskInQueue(std::move(task));
        }
        catch (const std::exception &e)
        {
            invokeLlmError(
                std::move(exceptionCallback),
                llmError(LlmErrorCode::kInternalError, provider_,
                         std::string("failed to queue worker task: ") +
                             e.what()));
        }
        catch (...)
        {
            invokeLlmError(
                std::move(exceptionCallback),
                llmError(LlmErrorCode::kInternalError, provider_,
                         "failed to queue worker task"));
        }
    }

    void chatStream(const ChatRequest &request,
                    StreamTokenCallback &&tokenCallback,
                    ChatCallback &&resultCallback,
                    LlmExceptionCallback &&exceptionCallback) override
    {
        launch(
            [this, request, tokenCallback = std::move(tokenCallback)]() {
                return doStream(request, tokenCallback);
            },
            std::move(resultCallback), std::move(exceptionCallback));
    }

  protected:
    virtual BuiltRequest buildRequest(const ChatRequest &request,
                                      bool stream) = 0;
    virtual ChatResponse parseResponse(const JsonValue &root,
                                       int httpStatus) = 0;
    virtual void applyAuth(HttpRequestPtr &req) = 0;
    virtual void onStreamEvent(const std::string &eventName,
                               const JsonValue &data,
                               const StreamTokenCallback &tokenCallback,
                               StreamAccum &accum) = 0;
    virtual ChatResponse finishStream(int httpStatus,
                                      StreamAccum &accum) = 0;

    void accumAppend(StreamAccum &accum,
                     std::string &target,
                     std::string_view piece)
    {
        const size_t cap = options_.maxResponseBytes;
        if (cap > 0 &&
            (piece.size() > cap || accum.accumulatedBytes > cap - piece.size()))
        {
            accum.overCap = true;
            throw llmError(LlmErrorCode::kConversionError,
                           provider_,
                           "stream exceeds maxResponseBytes");
        }
        accum.accumulatedBytes += piece.size();
        target.append(piece);
    }

    LlmProvider provider_;
    LlmClientOptions options_;
    std::string origin_;
    std::string prefix_;
    HttpClientPtr http_;
    std::shared_ptr<ultrantor::ConcurrentTaskQueue> taskQueue_;
    CircuitBreaker breaker_;

    void requireModel(const ChatRequest &request)
    {
        if (request.model.empty() || hasControlChar(request.model))
        {
            throw llmError(LlmErrorCode::kInvalidArgument, provider_,
                           "model must not be empty");
        }
    }

  private:
    void launch(const std::function<ChatResponse()> &operation,
                ChatCallback &&resultCallback,
                LlmExceptionCallback &&exceptionCallback)
    {
        auto self = shared_from_this();
        auto queue = taskQueue_;
        try
        {
            if (!queue)
            {
                throw llmError(LlmErrorCode::kInternalError,
                               provider_,
                               "no task queue available");
            }
            std::function<void()> task =
                [self, queue, operation,
                 resultCallback = std::move(resultCallback),
                 exceptionCallback =
                     std::move(exceptionCallback)]() mutable {
                    try
                    {
                        ChatResponse response = operation();
                        invokeChat(resultCallback, response);
                    }
                    catch (const LlmException &e)
                    {
                        invokeLlmError(exceptionCallback, e);
                    }
                    catch (const std::exception &e)
                    {
                        invokeLlmError(
                            exceptionCallback,
                            llmError(LlmErrorCode::kInternalError,
                                     self->provider(), e.what()));
                    }
                    catch (...)
                    {
                        invokeLlmError(
                            exceptionCallback,
                            llmError(LlmErrorCode::kInternalError,
                                     self->provider(), "unknown error"));
                    }
                };
            queue->runTaskInQueue(std::move(task));
        }
        catch (const std::exception &e)
        {
            invokeLlmError(exceptionCallback,
                           llmError(LlmErrorCode::kInternalError, provider_,
                                    std::string("failed to queue worker "
                                                "task: ") +
                                        e.what()));
        }
        catch (...)
        {
            invokeLlmError(exceptionCallback,
                           llmError(LlmErrorCode::kInternalError, provider_,
                                    "failed to queue worker task"));
        }
    }

    HttpRequestPtr makeHttpRequest(const BuiltRequest &built,
                                   const std::string &serializedBody)
    {
        auto req = HttpRequest::newHttpRequest();
        req->setMethod(Post);
        req->setPath(prefix_ + built.path);
        for (const auto &[key, value] : built.query)
        {
            req->setQueryParameter(key, value);
        }
        req->setBody(serializedBody);
        req->setContentTypeString(std::string_view("application/json"));
        applyAuth(req);
        return req;
    }

    bool breakerAllows()
    {
        return !options_.enableCircuitBreaker || breaker_.allow();
    }
    void breakerSuccess()
    {
        if (options_.enableCircuitBreaker)
        {
            breaker_.recordSuccess();
        }
    }
    void breakerFailure()
    {
        if (options_.enableCircuitBreaker)
        {
            breaker_.recordFailure();
        }
    }

    // Performs ONE chat attempt. Returns true and fills responseOut on
    // success. Returns false (retryable failure) and fills delayOut
    // with the backoff delay when another attempt is allowed. Throws
    // LlmException on final or non-retryable failure. Runs on a task
    // queue worker; never sleeps.
    bool chatAttempt(const BuiltRequest &built,
                     const std::string &serializedBody,
                     int attempt,
                     bool lastAttempt,
                     ChatResponse &responseOut,
                     double &delayOut)
    {
        auto req = makeHttpRequest(built, serializedBody);
        auto [res, resp] = http_->sendRequest(req, options_.timeout);
        if (res != ReqResult::Ok || !resp)
        {
            if (!lastAttempt)
            {
                delayOut = backoffDelaySeconds(options_, attempt);
                return false;
            }
            breakerFailure();
            throw transportError(
                res == ReqResult::Ok ? ReqResult::NetworkFailure : res,
                provider_);
        }
        const int status = static_cast<int>(resp->statusCode());
        if (status >= 200 && status < 300)
        {
            breakerSuccess();
            JsonValue root;
            const std::string_view body = resp->body();
            std::string errs;
            if (body.empty() ||
                !JsonValue::tryParse(body, root, &errs))
            {
                breakerFailure();
                throw llmError(
                    LlmErrorCode::kConversionError, provider_,
                    "invalid JSON in response: " + excerpt(errs));
            }
            ChatResponse response = parseResponse(root, status);
            response.raw = std::move(root);
            response.httpStatus = status;
            response.ok = true;
            responseOut = std::move(response);
            return true;
        }
        const bool retryable = status == 429 || status >= 500;
        if (retryable && !lastAttempt)
        {
            delayOut = backoffDelaySeconds(options_, attempt);
            return false;
        }
        if (retryable)
        {
            breakerFailure();
        }
        else
        {
            breakerSuccess();
        }
        throw llmError(LlmErrorCode::kServerError, provider_,
                       "HTTP " + std::to_string(status) + ": " +
                           excerpt(resp->body()),
                       status);
    }

    // Runs one attempt of the chat retry chain on a worker thread.
    // Retryable failures are rescheduled through a loop timer instead
    // of sleeping, so the bounded worker pool stays available for
    // other requests while an upstream is degraded.
    void runChatWithRetries(const ChatRequest &request,
                            int attempt,
                            ChatCallback resultCallback,
                            LlmExceptionCallback exceptionCallback)
    {
        try
        {
            // The breaker is consulted once per chain (as before);
            // individual attempts keep recording success/failure.
            if (attempt == 0 && !breakerAllows())
            {
                throw llmError(LlmErrorCode::kCircuitOpen, provider_,
                               "circuit breaker is open");
            }
            const int attempts = options_.maxRetries + 1;
            BuiltRequest built = buildRequest(request, false);
            const std::string serializedBody = jsonText(built.body);
            ChatResponse response;
            double delaySeconds = 0.0;
            const bool retry = !chatAttempt(
                built, serializedBody, attempt, attempt + 1 == attempts,
                response, delaySeconds);
            if (!retry)
            {
                invokeChat(std::move(resultCallback), response);
                return;
            }
            scheduleChatRetry(request, attempt + 1, delaySeconds,
                              std::move(resultCallback),
                              std::move(exceptionCallback));
        }
        catch (const LlmException &e)
        {
            invokeLlmError(std::move(exceptionCallback), e);
        }
        catch (const std::exception &e)
        {
            invokeLlmError(
                std::move(exceptionCallback),
                llmError(LlmErrorCode::kInternalError, provider_, e.what()));
        }
        catch (...)
        {
            invokeLlmError(
                std::move(exceptionCallback),
                llmError(LlmErrorCode::kInternalError, provider_,
                         "unknown error"));
        }
    }

    void scheduleChatRetry(const ChatRequest &request,
                           int nextAttempt,
                           double delaySeconds,
                           ChatCallback resultCallback,
                           LlmExceptionCallback exceptionCallback)
    {
        auto self = shared_from_this();
        auto queue = taskQueue_;
        auto runNext =
            [self, queue, request, nextAttempt,
             resultCallback = std::move(resultCallback),
             exceptionCallback = std::move(exceptionCallback)]() mutable {
                if (!queue)
                {
                    invokeLlmError(
                        std::move(exceptionCallback),
                        llmError(LlmErrorCode::kInternalError,
                                 self->provider(),
                                 "no task queue available"));
                    return;
                }
                std::function<void()> task =
                    [self, queue, request, nextAttempt,
                     resultCallback,
                     exceptionCallback]() mutable {
                        self->runChatWithRetries(
                            request, nextAttempt,
                            std::move(resultCallback),
                            std::move(exceptionCallback));
                    };
                queue->runTaskInQueue(std::move(task));
            };
        auto *loop = http_ ? http_->getLoop() : nullptr;
        if (loop != nullptr && delaySeconds > 0.0)
        {
            loop->runAfter(delaySeconds, std::move(runNext));
            return;
        }
        runNext();
    }

    struct StreamState
    {
        SseParser parser;
        StreamTokenCallback tokenCallback;
        std::optional<LlmException> error;
        std::string rawPrefix;
    };

    ChatResponse doStream(const ChatRequest &request,
                          const StreamTokenCallback &tokenCallback)
    {
        if (!breakerAllows())
        {
            throw llmError(LlmErrorCode::kCircuitOpen, provider_,
                           "circuit breaker is open");
        }
        BuiltRequest built = buildRequest(request, true);
        const std::string serializedBody = jsonText(built.body);
        HttpClientPtr client;
        try
        {
            client = HttpClient::newHttpClient(origin_,
                                               options_.loop,
                                               options_.validateCert);
        }
        catch (const std::exception &e)
        {
            breakerFailure();
            throw llmError(LlmErrorCode::kConnection, provider_,
                           std::string("failed to create streaming HTTP "
                                       "client: ") +
                               e.what());
        }
        for (const auto &[field, value] : options_.headers)
        {
            client->addHeader(field, value);
        }
        if (options_.maxResponseBytes > 0)
        {
            client->setMaxResponseBodySize(options_.maxResponseBytes);
        }
        auto accum = std::make_shared<StreamAccum>();
        auto state = std::make_shared<StreamState>();
        state->tokenCallback = tokenCallback;
        ProviderBase *self = this;
        client->setStreamCallback(
            [state, self, accum](const char *data, size_t length) {
                if (state->error)
                {
                    return;
                }
                if (state->rawPrefix.size() < kMaxErrorExcerpt)
                {
                    const size_t room = kMaxErrorExcerpt - state->rawPrefix.size();
                    state->rawPrefix.append(
                        data, length < room ? length : room);
                }
                try
                {
                    state->parser.feed(
                        std::string_view(data, length),
                        [state, self, accum](const SseEventView &event) {
                            if (state->error)
                            {
                                return;
                            }
                            const std::string_view payload = event.data;
                            if (payload.empty() || payload == "[DONE]")
                            {
                                return;
                            }
                            JsonValue parsed;
                            if (!JsonValue::tryParse(payload, parsed))
                            {
                                state->error = llmError(
                                    LlmErrorCode::kConversionError,
                                    self->provider_,
                                    "invalid SSE event JSON");
                                return;
                            }
                            self->onStreamEvent(std::string(event.event),
                                                parsed,
                                                state->tokenCallback,
                                                *accum);
                        });
                }
                catch (const LlmException &e)
                {
                    state->error = e;
                }
                catch (const std::exception &e)
                {
                    state->error = llmError(LlmErrorCode::kInternalError,
                                            self->provider_, e.what());
                }
                catch (...)
                {
                    state->error = llmError(LlmErrorCode::kInternalError,
                                            self->provider_,
                                            "unknown streaming error");
                }
            });
        auto req = makeHttpRequest(built, serializedBody);
        req->addHeader("Accept", "text/event-stream");
        auto [res, resp] = client->sendRequest(req, options_.timeout);
        if (state->error)
        {
            throw *state->error;
        }
        if (res != ReqResult::Ok || !resp)
        {
            breakerFailure();
            throw transportError(
                res == ReqResult::Ok ? ReqResult::NetworkFailure : res,
                provider_);
        }
        const int status = static_cast<int>(resp->statusCode());
        if (status >= 400)
        {
            if (status == 429 || status >= 500)
            {
                breakerFailure();
            }
            else
            {
                breakerSuccess();
            }
            const std::string_view body = resp->body();
            throw llmError(LlmErrorCode::kServerError, provider_,
                           "HTTP " + std::to_string(status) + ": " +
                               excerpt(body.empty()
                                           ? std::string_view(state->rawPrefix)
                                           : body),
                           status);
        }
        breakerSuccess();
        ChatResponse response = finishStream(status, *accum);
        response.httpStatus = status;
        response.ok = true;
        return response;
    }
};

class OpenAiClient final : public ProviderBase
{
  public:
    explicit OpenAiClient(const LlmClientOptions &options)
        : ProviderBase(LlmProvider::OpenAI, options, "https://api.openai.com")
    {
    }

  protected:
    void applyAuth(HttpRequestPtr &req) override
    {
        if (!options_.apiKey.empty())
        {
            req->addHeader("Authorization", "Bearer " + options_.apiKey);
        }
    }

    BuiltRequest buildRequest(const ChatRequest &request, bool stream) override
    {
        requireModel(request);
        JsonValue body(JsonValue::Type::Object);
        body.insertOrAssign("model", JsonValue(request.model));
        JsonValue messages(JsonValue::Type::Array);
        for (const auto &message : request.messages)
        {
            JsonValue item(JsonValue::Type::Object);
            item.insertOrAssign("role", JsonValue(message.role));
            if (message.role == "tool")
            {
                item.insertOrAssign("tool_call_id",
                                    JsonValue(message.toolCallId));
                if (!message.name.empty())
                {
                    item.insertOrAssign("name", JsonValue(message.name));
                }
                item.insertOrAssign("content", JsonValue(message.content));
            }
            else
            {
                item.insertOrAssign("content", JsonValue(message.content));
                if (!message.toolCalls.empty())
                {
                    JsonValue calls(JsonValue::Type::Array);
                    for (const auto &call : message.toolCalls)
                    {
                        JsonValue entry(JsonValue::Type::Object);
                        entry.insertOrAssign("id", JsonValue(call.id));
                        entry.insertOrAssign("type",
                                             JsonValue("function"));
                        JsonValue function(JsonValue::Type::Object);
                        function.insertOrAssign("name", JsonValue(call.name));
                        function.insertOrAssign(
                            "arguments", JsonValue(jsonText(call.arguments)));
                        entry.insertOrAssign("function",
                                             std::move(function));
                        calls.append(std::move(entry));
                    }
                    item.insertOrAssign("tool_calls", std::move(calls));
                }
            }
            messages.append(std::move(item));
        }
        body.insertOrAssign("messages", std::move(messages));
        if (!request.tools.empty())
        {
            JsonValue tools(JsonValue::Type::Array);
            for (const auto &tool : request.tools)
            {
                JsonValue entry(JsonValue::Type::Object);
                entry.insertOrAssign("type", JsonValue("function"));
                JsonValue function(JsonValue::Type::Object);
                function.insertOrAssign("name", JsonValue(tool.name));
                function.insertOrAssign("description",
                                        JsonValue(tool.description));
                function.insertOrAssign("parameters",
                                        objectOrEmptySchema(tool.parameters));
                entry.insertOrAssign("function", std::move(function));
                tools.append(std::move(entry));
            }
            body.insertOrAssign("tools", std::move(tools));
        }
        if (request.temperature >= 0)
        {
            body.insertOrAssign("temperature", JsonValue(request.temperature));
        }
        if (request.maxTokens > 0)
        {
            body.insertOrAssign("max_tokens", JsonValue(request.maxTokens));
        }
        body.insertOrAssign("stream", JsonValue(stream));
        if (stream)
        {
            JsonValue streamOptions(JsonValue::Type::Object);
            streamOptions.insertOrAssign("include_usage", JsonValue(true));
            body.insertOrAssign("stream_options", std::move(streamOptions));
        }
        mergeExtra(body, request.extra);
        return BuiltRequest{"/v1/chat/completions", std::move(body), {}};
    }

    ChatResponse parseResponse(const JsonValue &root, int ) override
    {
        ChatResponse response;
        response.id = stringField(root, "id");
        response.model = stringField(root, "model");
        if (root.isObject() && root.isMember("usage"))
        {
            const JsonValue &usage = root["usage"];
            response.usage.promptTokens = intField(usage, "prompt_tokens");
            response.usage.completionTokens =
                intField(usage, "completion_tokens");
            response.usage.totalTokens = intField(usage, "total_tokens");
        }
        if (!root.isObject() || !root.isMember("choices") ||
            !root["choices"].isArray() || root["choices"].empty())
        {
            throw llmError(LlmErrorCode::kConversionError, provider_,
                           "OpenAI response has no choices");
        }
        const JsonValue &choice = root["choices"][0];
        response.finishReason = stringField(choice, "finish_reason");
        if (choice.isMember("message"))
        {
            const JsonValue &message = choice["message"];
            response.content = stringField(message, "content");
            if (message.isMember("tool_calls") &&
                message["tool_calls"].isArray())
            {
                for (const auto &item : message["tool_calls"])
                {
                    ToolCall call;
                    call.id = stringField(item, "id");
                    if (item.isMember("function"))
                    {
                        const JsonValue &function = item["function"];
                        call.name = stringField(function, "name");
                        call.arguments = parseJsonOrString(
                            stringField(function, "arguments"));
                    }
                    response.toolCalls.push_back(std::move(call));
                }
            }
        }
        return response;
    }

    void onStreamEvent(const std::string & ,
                       const JsonValue &data,
                       const StreamTokenCallback &tokenCallback,
                       StreamAccum &accum) override
    {
        if (!data.isObject())
        {
            return;
        }
        if (accum.id.empty())
        {
            accum.id = stringField(data, "id");
        }
        const std::string model = stringField(data, "model");
        if (!model.empty())
        {
            accum.model = model;
        }
        if (data.isMember("usage"))
        {
            const JsonValue &usage = data["usage"];
            accum.usage.promptTokens = intField(usage, "prompt_tokens");
            accum.usage.completionTokens =
                intField(usage, "completion_tokens");
            accum.usage.totalTokens = intField(usage, "total_tokens");
        }
        if (!data.isMember("choices") || !data["choices"].isArray() ||
            data["choices"].empty())
        {
            return;
        }
        const JsonValue &choice = data["choices"][0];
        const std::string finish = stringField(choice, "finish_reason");
        if (!finish.empty())
        {
            accum.finish = finish;
        }
        if (!choice.isMember("delta"))
        {
            return;
        }
        const JsonValue &delta = choice["delta"];
        const std::string text = stringField(delta, "content");
        if (!text.empty())
        {
            accumAppend(accum, accum.content, text);
            if (tokenCallback)
            {
                tokenCallback(std::string_view(text));
            }
        }
        if (delta.isMember("tool_calls") && delta["tool_calls"].isArray())
        {
            for (const auto &item : delta["tool_calls"])
            {
                const int64_t index = intField(item, "index");
                const int key = static_cast<int>(index);
                ToolCall &call = accum.tools[key];
                const std::string id = stringField(item, "id");
                if (!id.empty())
                {
                    call.id = id;
                }
                if (item.isMember("function"))
                {
                    const JsonValue &function = item["function"];
                    const std::string name = stringField(function, "name");
                    if (!name.empty())
                    {
                        call.name = name;
                    }
                    accumAppend(accum,
                                accum.fragments[key],
                                stringField(function, "arguments"));
                }
            }
        }
    }

    ChatResponse finishStream(int, StreamAccum &accum) override
    {
        ChatResponse response;
        response.content = accum.content;
        response.finishReason = accum.finish;
        response.id = accum.id;
        response.model = accum.model;
        response.usage = accum.usage;
        for (auto &[index, call] : accum.tools)
        {
            call.arguments = parseJsonOrString(accum.fragments[index]);
            response.toolCalls.push_back(std::move(call));
        }
        return response;
    }

};

class AnthropicClient final : public ProviderBase
{
  public:
    explicit AnthropicClient(const LlmClientOptions &options)
        : ProviderBase(LlmProvider::Anthropic, options,
                       "https://api.anthropic.com")
    {
    }

  protected:
    void applyAuth(HttpRequestPtr &req) override
    {
        if (!options_.apiKey.empty())
        {
            req->addHeader("x-api-key", options_.apiKey);
        }
        req->addHeader("anthropic-version", "2023-06-01");
    }

    BuiltRequest buildRequest(const ChatRequest &request, bool stream) override
    {
        requireModel(request);
        std::string systemText;
        JsonValue messages(JsonValue::Type::Array);
        for (const auto &message : request.messages)
        {
            if (message.role == "system")
            {
                if (!systemText.empty())
                {
                    systemText.push_back('\n');
                }
                systemText += message.content;
                continue;
            }
            JsonValue item(JsonValue::Type::Object);
            if (message.role == "tool")
            {
                item.insertOrAssign("role", JsonValue("user"));
                JsonValue content(JsonValue::Type::Array);
                JsonValue block(JsonValue::Type::Object);
                block.insertOrAssign("type", JsonValue("tool_result"));
                block.insertOrAssign("tool_use_id",
                                     JsonValue(message.toolCallId));
                block.insertOrAssign("content", JsonValue(message.content));
                content.append(std::move(block));
                item.insertOrAssign("content", std::move(content));
            }
            else if (message.role == "assistant")
            {
                item.insertOrAssign("role", JsonValue("assistant"));
                JsonValue content(JsonValue::Type::Array);
                if (!message.content.empty())
                {
                    JsonValue block(JsonValue::Type::Object);
                    block.insertOrAssign("type", JsonValue("text"));
                    block.insertOrAssign("text", JsonValue(message.content));
                    content.append(std::move(block));
                }
                for (const auto &call : message.toolCalls)
                {
                    JsonValue block(JsonValue::Type::Object);
                    block.insertOrAssign("type", JsonValue("tool_use"));
                    block.insertOrAssign("id", JsonValue(call.id));
                    block.insertOrAssign("name", JsonValue(call.name));
                    block.insertOrAssign("input",
                                         wrapValueObject(call.arguments));
                    content.append(std::move(block));
                }
                if (content.empty())
                {
                    JsonValue block(JsonValue::Type::Object);
                    block.insertOrAssign("type", JsonValue("text"));
                    block.insertOrAssign("text", JsonValue(""));
                    content.append(std::move(block));
                }
                item.insertOrAssign("content", std::move(content));
            }
            else
            {
                item.insertOrAssign("role", JsonValue("user"));
                JsonValue content(JsonValue::Type::Array);
                JsonValue block(JsonValue::Type::Object);
                block.insertOrAssign("type", JsonValue("text"));
                block.insertOrAssign("text", JsonValue(message.content));
                content.append(std::move(block));
                item.insertOrAssign("content", std::move(content));
            }
            messages.append(std::move(item));
        }
        if (messages.empty())
        {
            throw llmError(LlmErrorCode::kInvalidArgument, provider_,
                           "Anthropic needs at least one non-system message");
        }
        JsonValue body(JsonValue::Type::Object);
        body.insertOrAssign("model", JsonValue(request.model));
        if (!systemText.empty())
        {
            body.insertOrAssign("system", JsonValue(systemText));
        }
        body.insertOrAssign("messages", std::move(messages));
        body.insertOrAssign(
            "max_tokens",
            JsonValue(request.maxTokens > 0 ? request.maxTokens : 1024));
        if (request.temperature >= 0)
        {
            body.insertOrAssign("temperature", JsonValue(request.temperature));
        }
        if (!request.tools.empty())
        {
            JsonValue tools(JsonValue::Type::Array);
            for (const auto &tool : request.tools)
            {
                JsonValue entry(JsonValue::Type::Object);
                entry.insertOrAssign("name", JsonValue(tool.name));
                entry.insertOrAssign("description",
                                     JsonValue(tool.description));
                entry.insertOrAssign("input_schema",
                                     objectOrEmptySchema(tool.parameters));
                tools.append(std::move(entry));
            }
            body.insertOrAssign("tools", std::move(tools));
        }
        body.insertOrAssign("stream", JsonValue(stream));
        mergeExtra(body, request.extra);
        return BuiltRequest{"/v1/messages", std::move(body), {}};
    }

    ChatResponse parseResponse(const JsonValue &root, int ) override
    {
        ChatResponse response;
        response.id = stringField(root, "id");
        response.model = stringField(root, "model");
        response.finishReason = stringField(root, "stop_reason");
        if (root.isObject() && root.isMember("usage"))
        {
            const JsonValue &usage = root["usage"];
            response.usage.promptTokens = intField(usage, "input_tokens");
            response.usage.completionTokens =
                intField(usage, "output_tokens");
            response.usage.totalTokens = response.usage.promptTokens +
                                         response.usage.completionTokens;
        }
        if (root.isObject() && root.isMember("content") &&
            root["content"].isArray())
        {
            for (const auto &block : root["content"])
            {
                const std::string type = stringField(block, "type");
                if (type == "text")
                {
                    response.content += stringField(block, "text");
                }
                else if (type == "tool_use")
                {
                    ToolCall call;
                    call.id = stringField(block, "id");
                    call.name = stringField(block, "name");
                    if (block.isMember("input"))
                    {
                        call.arguments = block["input"];
                    }
                    response.toolCalls.push_back(std::move(call));
                }
            }
        }
        return response;
    }

    void onStreamEvent(const std::string &eventName,
                       const JsonValue &data,
                       const StreamTokenCallback &tokenCallback,
                       StreamAccum &accum) override
    {
        if (!data.isObject())
        {
            return;
        }
        if (eventName == "message_start" && data.isMember("message"))
        {
            const JsonValue &message = data["message"];
            accum.id = stringField(message, "id");
            accum.model = stringField(message, "model");
            if (message.isMember("usage"))
            {
                accum.usage.promptTokens =
                    intField(message["usage"], "input_tokens");
            }
            return;
        }
        if (eventName == "content_block_start" && data.isMember("content_block"))
        {
            const JsonValue &block = data["content_block"];
            if (stringField(block, "type") == "tool_use")
            {
                ToolCall call;
                call.id = stringField(block, "id");
                call.name = stringField(block, "name");
                call.arguments = JsonValue(JsonValue::Type::Object);
                accum.blockToTool[static_cast<int>(intField(data, "index"))] =
                    accum.toolList.size();
                accum.toolList.push_back(std::move(call));
            }
            return;
        }
        if (eventName == "content_block_delta" && data.isMember("delta"))
        {
            const JsonValue &delta = data["delta"];
            const std::string type = stringField(delta, "type");
            if (type == "text_delta")
            {
                const std::string text = stringField(delta, "text");
                accumAppend(accum, accum.content, text);
                if (tokenCallback && !text.empty())
                {
                    tokenCallback(std::string_view(text));
                }
            }
            else if (type == "input_json_delta")
            {
                accumAppend(accum,
                            accum.fragments[static_cast<int>(
                                intField(data, "index"))],
                            stringField(delta, "partial_json"));
            }
            return;
        }
        if (eventName == "message_delta")
        {
            if (data.isMember("delta"))
            {
                const std::string stop =
                    stringField(data["delta"], "stop_reason");
                if (!stop.empty())
                {
                    accum.finish = stop;
                }
            }
            if (data.isMember("usage"))
            {
                accum.usage.completionTokens =
                    intField(data["usage"], "output_tokens");
            }
        }
    }

    ChatResponse finishStream(int, StreamAccum &accum) override
    {
        ChatResponse response;
        response.content = accum.content;
        response.finishReason = accum.finish;
        response.id = accum.id;
        response.model = accum.model;
        response.usage = accum.usage;
        response.usage.totalTokens = response.usage.promptTokens +
                                     response.usage.completionTokens;
        response.toolCalls = accum.toolList;
        for (auto &[blockIndex, toolIndex] : accum.blockToTool)
        {
            const std::string &fragment = accum.fragments[blockIndex];
            if (!fragment.empty() && toolIndex < response.toolCalls.size())
            {
                response.toolCalls[toolIndex].arguments =
                    parseJsonOrString(fragment);
            }
        }
        return response;
    }

};

class GeminiClient final : public ProviderBase
{
  public:
    explicit GeminiClient(const LlmClientOptions &options)
        : ProviderBase(LlmProvider::Gemini, options,
                       "https://generativelanguage.googleapis.com")
    {
    }

  protected:
    void applyAuth(HttpRequestPtr &req) override
    {
        if (!options_.apiKey.empty())
        {
            req->addHeader("x-goog-api-key", options_.apiKey);
        }
    }

    BuiltRequest buildRequest(const ChatRequest &request, bool stream) override
    {
        requireModel(request);
        std::string systemText;
        JsonValue contents(JsonValue::Type::Array);
        for (const auto &message : request.messages)
        {
            if (message.role == "system")
            {
                if (!systemText.empty())
                {
                    systemText.push_back('\n');
                }
                systemText += message.content;
                continue;
            }
            JsonValue item(JsonValue::Type::Object);
            JsonValue parts(JsonValue::Type::Array);
            if (message.role == "tool")
            {
                item.insertOrAssign("role", JsonValue("user"));
                JsonValue functionResponse(JsonValue::Type::Object);
                functionResponse.insertOrAssign(
                    "name",
                    JsonValue(message.name.empty() ? message.toolCallId
                                                   : message.name));
                JsonValue parsed;
                JsonValue responseValue;
                if (JsonValue::tryParse(message.content, parsed) &&
                    parsed.isObject())
                {
                    responseValue = parsed;
                }
                else
                {
                    responseValue = JsonValue(JsonValue::Type::Object);
                    responseValue.insertOrAssign("result",
                                                 JsonValue(message.content));
                }
                functionResponse.insertOrAssign("response",
                                                std::move(responseValue));
                JsonValue part(JsonValue::Type::Object);
                part.insertOrAssign("functionResponse",
                                    std::move(functionResponse));
                parts.append(std::move(part));
            }
            else
            {
                item.insertOrAssign(
                    "role",
                    JsonValue(message.role == "assistant" ? "model" : "user"));
                if (!message.content.empty() || message.toolCalls.empty())
                {
                    JsonValue part(JsonValue::Type::Object);
                    part.insertOrAssign("text", JsonValue(message.content));
                    parts.append(std::move(part));
                }
                for (const auto &call : message.toolCalls)
                {
                    JsonValue functionCall(JsonValue::Type::Object);
                    functionCall.insertOrAssign("name", JsonValue(call.name));
                    functionCall.insertOrAssign(
                        "args", wrapValueObject(call.arguments));
                    if (!call.id.empty())
                    {
                        functionCall.insertOrAssign("id", JsonValue(call.id));
                    }
                    JsonValue part(JsonValue::Type::Object);
                    part.insertOrAssign("functionCall",
                                        std::move(functionCall));
                    parts.append(std::move(part));
                }
            }
            item.insertOrAssign("parts", std::move(parts));
            contents.append(std::move(item));
        }
        if (contents.empty())
        {
            throw llmError(LlmErrorCode::kInvalidArgument, provider_,
                           "Gemini needs at least one non-system message");
        }
        JsonValue body(JsonValue::Type::Object);
        body.insertOrAssign("contents", std::move(contents));
        if (!systemText.empty())
        {
            JsonValue instruction(JsonValue::Type::Object);
            JsonValue parts(JsonValue::Type::Array);
            JsonValue part(JsonValue::Type::Object);
            part.insertOrAssign("text", JsonValue(systemText));
            parts.append(std::move(part));
            instruction.insertOrAssign("parts", std::move(parts));
            body.insertOrAssign("systemInstruction", std::move(instruction));
        }
        if (!request.tools.empty())
        {
            JsonValue declarations(JsonValue::Type::Array);
            for (const auto &tool : request.tools)
            {
                JsonValue entry(JsonValue::Type::Object);
                entry.insertOrAssign("name", JsonValue(tool.name));
                entry.insertOrAssign("description",
                                     JsonValue(tool.description));
                entry.insertOrAssign("parameters",
                                     objectOrEmptySchema(tool.parameters));
                declarations.append(std::move(entry));
            }
            JsonValue toolEntry(JsonValue::Type::Object);
            toolEntry.insertOrAssign("functionDeclarations",
                                     std::move(declarations));
            JsonValue tools(JsonValue::Type::Array);
            tools.append(std::move(toolEntry));
            body.insertOrAssign("tools", std::move(tools));
        }
        JsonValue generationConfig(JsonValue::Type::Object);
        if (request.temperature >= 0)
        {
            generationConfig.insertOrAssign("temperature",
                                            JsonValue(request.temperature));
        }
        if (request.maxTokens > 0)
        {
            generationConfig.insertOrAssign("maxOutputTokens",
                                            JsonValue(request.maxTokens));
        }
        if (!generationConfig.empty())
        {
            body.insertOrAssign("generationConfig",
                                std::move(generationConfig));
        }
        mergeExtra(body, request.extra);
        std::string path = "/v1beta/models/" +
                           drogon::utils::urlEncodeComponent(request.model);
        BuiltRequest built;
        if (stream)
        {
            built.path = path + ":streamGenerateContent";
            built.query.emplace_back("alt", "sse");
        }
        else
        {
            built.path = path + ":generateContent";
        }
        built.body = std::move(body);
        return built;
    }

    void applyCandidate(const JsonValue &candidate,
                        ChatResponse &response,
                        const StreamTokenCallback *tokenCallback,
                        StreamAccum *accum = nullptr)
    {
        if (!candidate.isObject() || !candidate.isMember("content"))
        {
            return;
        }
        const JsonValue &content = candidate["content"];
        if (!content.isMember("parts") || !content["parts"].isArray())
        {
            return;
        }
        for (const auto &part : content["parts"])
        {
            if (part.isMember("text") && part["text"].isString())
            {
                const std::string text = part["text"].asString();
                if (accum != nullptr)
                {
                    accumAppend(*accum, response.content, text);
                }
                else
                {
                    response.content += text;
                }
                if (tokenCallback && *tokenCallback && !text.empty())
                {
                    (*tokenCallback)(std::string_view(text));
                }
            }
            else if (part.isMember("functionCall"))
            {
                const JsonValue &functionCall = part["functionCall"];
                ToolCall call;
                call.name = stringField(functionCall, "name");
                call.id = stringField(functionCall, "id");
                if (call.id.empty())
                {
                    call.id = "gemini_call_" +
                              std::to_string(response.toolCalls.size());
                }
                if (functionCall.isMember("args"))
                {
                    call.arguments = functionCall["args"];
                }
                response.toolCalls.push_back(std::move(call));
            }
        }
        const std::string finish = stringField(candidate, "finishReason");
        if (!finish.empty())
        {
            response.finishReason = finish;
        }
    }

    void applyUsage(const JsonValue &root, LlmUsage &usage)
    {
        if (!root.isObject() || !root.isMember("usageMetadata"))
        {
            return;
        }
        const JsonValue &metadata = root["usageMetadata"];
        usage.promptTokens = intField(metadata, "promptTokenCount");
        usage.completionTokens = intField(metadata, "candidatesTokenCount");
        usage.totalTokens = intField(metadata, "totalTokenCount");
    }

    ChatResponse parseResponse(const JsonValue &root, int ) override
    {
        ChatResponse response;
        response.model = stringField(root, "modelVersion");
        applyUsage(root, response.usage);
        if (root.isObject() && root.isMember("candidates") &&
            root["candidates"].isArray() && !root["candidates"].empty())
        {
            applyCandidate(root["candidates"][0], response, nullptr);
        }
        return response;
    }

    void onStreamEvent(const std::string & ,
                       const JsonValue &data,
                       const StreamTokenCallback &tokenCallback,
                       StreamAccum &accum) override
    {
        if (!data.isObject())
        {
            return;
        }
        if (data.isMember("candidates") && data["candidates"].isArray() &&
            !data["candidates"].empty())
        {
            applyCandidate(data["candidates"][0],
                           accum.geminiResponse,
                           &tokenCallback,
                           &accum);
        }
        applyUsage(data, accum.geminiResponse.usage);
    }

    ChatResponse finishStream(int, StreamAccum &accum) override
    {
        return accum.geminiResponse;
    }
};

}

std::shared_ptr<LlmClient> LlmClient::newLlmClient(
    LlmProvider provider, const LlmClientOptions &options)
{
    switch (provider)
    {
        case LlmProvider::OpenAI:
            return std::make_shared<OpenAiClient>(options);
        case LlmProvider::Anthropic:
            return std::make_shared<AnthropicClient>(options);
        case LlmProvider::Gemini:
            return std::make_shared<GeminiClient>(options);
    }
    throw llmError(LlmErrorCode::kInvalidArgument, provider,
                   "unknown provider");
}

struct LlmGateway::Impl
{
    mutable std::mutex mutex;
    std::map<LlmProvider, std::shared_ptr<LlmClient>> clients;
    std::atomic<int64_t> promptTokens{0};
    std::atomic<int64_t> completionTokens{0};
    std::atomic<int64_t> totalTokens{0};
    mutable std::atomic<uint64_t> requests{0};
};

namespace
{
void recordUsage(const std::shared_ptr<LlmGateway::Impl> &impl,
                 const ChatResponse &response)
{
    impl->promptTokens.fetch_add(response.usage.promptTokens,
                                 std::memory_order_relaxed);
    impl->completionTokens.fetch_add(response.usage.completionTokens,
                                     std::memory_order_relaxed);
    impl->totalTokens.fetch_add(response.usage.totalTokens,
                                std::memory_order_relaxed);
    impl->requests.fetch_add(1, std::memory_order_relaxed);
}

std::string extractToolText(const JsonValue &result)
{
    if (result.isObject() && result.isMember("content") &&
        result["content"].isArray())
    {
        std::string text;
        for (const auto &block : result["content"])
        {
            if (block.isObject() && block.isMember("text") &&
                block["text"].isString())
            {
                if (!text.empty())
                {
                    text.push_back('\n');
                }
                text += block["text"].asString();
            }
        }
        if (!text.empty())
        {
            return text;
        }
    }
    return jsonText(result);
}

struct ToolLoopRunner : public std::enable_shared_from_this<ToolLoopRunner>
{
    std::shared_ptr<LlmGateway::Impl> impl;
    LlmProvider provider;
    ChatRequest request;
    mcp::McpClientPtr mcp;
    ToolLoopOptions options;
    int round{0};
    ChatCallback resultCallback;
    LlmExceptionCallback exceptionCallback;

    void fail(const LlmException &e)
    {
        invokeLlmError(exceptionCallback, e);
    }

    void start()
    {
        if (options.fetchToolsFromMcp && mcp)
        {
            mcp->listTools(
                [self = shared_from_this()](
                    const std::vector<mcp::McpToolInfo> &tools) {
                    if (!tools.empty())
                    {
                        self->request.tools.clear();
                        for (const auto &tool : tools)
                        {
                            ToolDefinition definition;
                            definition.name = tool.name;
                            definition.description = tool.description;
                            definition.parameters = tool.inputSchema;
                            self->request.tools.push_back(
                                std::move(definition));
                        }
                    }
                    self->runRound();
                },
                [self = shared_from_this()](const mcp::McpException &e) {
                    self->fail(llmError(LlmErrorCode::kConnection,
                                        self->provider,
                                        std::string("MCP tools/list failed: ") +
                                            e.what()));
                });
            return;
        }
        runRound();
    }

    void runRound()
    {
        std::shared_ptr<LlmClient> client;
        {
            std::lock_guard<std::mutex> lock(impl->mutex);
            auto it = impl->clients.find(provider);
            if (it != impl->clients.end())
            {
                client = it->second;
            }
        }
        if (!client)
        {
            fail(llmError(LlmErrorCode::kInvalidArgument, provider,
                          "no client registered for provider"));
            return;
        }
        auto self = shared_from_this();
        client->chat(
            request,
            [self](const ChatResponse &response) {
                recordUsage(self->impl, response);
                if (response.toolCalls.empty())
                {
                    invokeChat(self->resultCallback, response);
                    return;
                }
                if (self->round >= self->options.maxRounds)
                {
                    self->fail(llmError(
                        LlmErrorCode::kInvalidArgument, self->provider,
                        "tool loop exceeded maxRounds (" +
                            std::to_string(self->options.maxRounds) + ")"));
                    return;
                }
                ChatMessage assistant;
                assistant.role = "assistant";
                assistant.content = response.content;
                assistant.toolCalls = response.toolCalls;
                self->request.messages.push_back(std::move(assistant));
                self->executeTool(response, 0);
            },
            [self](const LlmException &e) { self->fail(e); });
    }

    void executeTool(const ChatResponse &response, size_t index)
    {
        if (index >= response.toolCalls.size())
        {
            ++round;
            runRound();
            return;
        }
        if (!mcp)
        {
            fail(llmError(LlmErrorCode::kInvalidArgument, provider,
                          "tool loop needs an MCP client"));
            return;
        }
        const ToolCall call = response.toolCalls[index];
        auto self = shared_from_this();
        mcp->callTool(
            call.name, call.arguments,
            [self, response, index, call](const mcp::McpResult &r) {
                self->request.messages.push_back(ChatMessage::toolResult(
                    call.id, call.name, extractToolText(r.result)));
                self->executeTool(response, index + 1);
            },
            [self](const mcp::McpException &e) {
                self->fail(llmError(LlmErrorCode::kConnection, self->provider,
                                    std::string("MCP tools/call failed: ") +
                                        e.what()));
            });
    }
};
}

LlmGateway::LlmGateway() : impl_(std::make_shared<Impl>())
{
}

LlmGateway::~LlmGateway() = default;

void LlmGateway::registerProvider(LlmProvider provider,
                                  const LlmClientOptions &options)
{
    addClient(provider, LlmClient::newLlmClient(provider, options));
}

void LlmGateway::addClient(LlmProvider provider,
                           std::shared_ptr<LlmClient> client)
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (client)
    {
        client->setTaskQueue(std::make_shared<
                             ultrantor::ConcurrentTaskQueue>(
                4, "llm-gateway"));
    }
    impl_->clients[provider] = std::move(client);
}

std::shared_ptr<LlmClient> LlmGateway::client(LlmProvider provider) const
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto it = impl_->clients.find(provider);
    return it == impl_->clients.end() ? nullptr : it->second;
}

void LlmGateway::chat(LlmProvider provider,
                      const ChatRequest &request,
                      ChatCallback &&resultCallback,
                      LlmExceptionCallback &&exceptionCallback)
{
    auto providerClient = client(provider);
    if (!providerClient)
    {
        invokeLlmError(exceptionCallback,
                       llmError(LlmErrorCode::kInvalidArgument, provider,
                                "no client registered for provider"));
        return;
    }
    auto impl = impl_;
    providerClient->chat(
        request,
        [impl, resultCallback = std::move(resultCallback)](
            const ChatResponse &response) mutable {
            recordUsage(impl, response);
            invokeChat(resultCallback, response);
        },
        std::move(exceptionCallback));
}

void LlmGateway::chatStream(LlmProvider provider,
                            const ChatRequest &request,
                            StreamTokenCallback &&tokenCallback,
                            ChatCallback &&resultCallback,
                            LlmExceptionCallback &&exceptionCallback)
{
    auto providerClient = client(provider);
    if (!providerClient)
    {
        invokeLlmError(exceptionCallback,
                       llmError(LlmErrorCode::kInvalidArgument, provider,
                                "no client registered for provider"));
        return;
    }
    auto impl = impl_;
    providerClient->chatStream(
        request, std::move(tokenCallback),
        [impl, resultCallback = std::move(resultCallback)](
            const ChatResponse &response) mutable {
            recordUsage(impl, response);
            invokeChat(resultCallback, response);
        },
        std::move(exceptionCallback));
}

void LlmGateway::runToolLoop(LlmProvider provider,
                             ChatRequest request,
                             mcp::McpClientPtr mcpClient,
                             ToolLoopOptions options,
                             ChatCallback &&resultCallback,
                             LlmExceptionCallback &&exceptionCallback)
{
    if (!mcpClient)
    {
        invokeLlmError(exceptionCallback,
                       llmError(LlmErrorCode::kInvalidArgument, provider,
                                "tool loop needs an MCP client"));
        return;
    }
    auto runner = std::make_shared<ToolLoopRunner>();
    runner->impl = impl_;
    runner->provider = provider;
    runner->request = std::move(request);
    runner->mcp = std::move(mcpClient);
    runner->options = options;
    runner->resultCallback = std::move(resultCallback);
    runner->exceptionCallback = std::move(exceptionCallback);
    runner->start();
}

ChatResponse LlmGateway::runToolLoopSync(LlmProvider provider,
                                         ChatRequest request,
                                         mcp::McpClientPtr mcpClient,
                                         ToolLoopOptions options)
{
    std::promise<ChatResponse> prom;
    auto future = prom.get_future();
    runToolLoop(provider, std::move(request), std::move(mcpClient), options,
                [&prom](const ChatResponse &r) { prom.set_value(r); },
                [&prom](const LlmException &e) {
                    prom.set_exception(std::make_exception_ptr(e));
                });
    return future.get();
}

LlmUsage LlmGateway::totalUsage() const
{
    LlmUsage usage;
    usage.promptTokens = impl_->promptTokens.load(std::memory_order_relaxed);
    usage.completionTokens =
        impl_->completionTokens.load(std::memory_order_relaxed);
    usage.totalTokens = impl_->totalTokens.load(std::memory_order_relaxed);
    return usage;
}

uint64_t LlmGateway::requestCount() const noexcept
{
    return impl_->requests.load(std::memory_order_relaxed);
}

void LlmGateway::resetUsage()
{
    impl_->promptTokens.store(0, std::memory_order_relaxed);
    impl_->completionTokens.store(0, std::memory_order_relaxed);
    impl_->totalTokens.store(0, std::memory_order_relaxed);
    impl_->requests.store(0, std::memory_order_relaxed);
}

}
}
