#include "RabbitConsumerImpl.h"

#include <ultrantor/utils/Logger.h>
#include <sys/time.h>
#include <utility>

namespace drogon
{
namespace nosql
{
using namespace rabbit_internal;

std::shared_ptr<RabbitConsumer> RabbitConsumer::newRabbitConsumer(
    const RabbitConsumerConfig &config,
    ultrantor::EventLoop *loop)
{
    return std::make_shared<RabbitConsumerImpl>(config, loop);
}

RabbitConsumerImpl::RabbitConsumerImpl(const RabbitConsumerConfig &config,
                                       ultrantor::EventLoop *loop)
    : config_(config), loop_(loop), prefetch_(config.prefetchCount)
{
    if (config.queue.empty())
    {
        throw RabbitException(
            RabbitErrorCode::kInvalidArgument,
            "rabbitmq consumer queue must be non-empty (server-named "
            "queues are not supported in round 1)");
    }
    if (config.bindToExchange && config.exchange.empty())
    {
        throw RabbitException(
            RabbitErrorCode::kInvalidArgument,
            "rabbitmq consumer bindToExchange requires a non-empty "
            "exchange");
    }
    if (config.pollTimeoutMs <= 0)
    {
        throw RabbitException(
            RabbitErrorCode::kInvalidArgument,
            "rabbitmq consumer pollTimeoutMs must be > 0 (a "
            "non-positive poll timeout would busy-spin or pass an "
            "invalid timeval to amqp_consume_message)");
    }
    conn_ = openConnection(config.connection);
    openChannel(conn_.get(), kConsumeChannel);
}

RabbitConsumerImpl::~RabbitConsumerImpl()
{
    stop();
}

bool RabbitConsumerImpl::onPollThread() const
{
    return pollThreadId_ != std::thread::id{} &&
           pollThreadId_ == std::this_thread::get_id();
}

void RabbitConsumerImpl::markFatal()
{
    std::lock_guard<std::mutex> lock(mutex_);
    fatal_ = true;
}

namespace
{
constexpr int64_t kReconnectInitialBackoffMs = 100;
constexpr int64_t kReconnectMaxBackoffMs = 30000;
} // namespace

void RabbitConsumerImpl::setupConsumeOnConnection()
{
    uint16_t prefetch = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        prefetch = prefetch_;
    }
    doApplyQos(prefetch);
    if (config_.autoDeclare)
    {
        (void)doDeclareQueue(config_.queue, config_.declareDurable,
                             config_.declareExclusive,
                             config_.declareAutoDelete,
                             config_.declareArguments);
    }
    if (config_.bindToExchange)
    {
        doDeclareExchange(config_.exchange,
                          rabbitExchangeTypeName(config_.exchangeType),
                          config_.exchangeDurable,
                          false, false);
        doBindQueue(config_.queue, config_.exchange,
                    config_.routingKey.empty() ? config_.queue
                                               : config_.routingKey);
    }
    amqp_basic_consume_ok_t *ok = amqp_basic_consume(
        conn_.get(), kConsumeChannel, bytesFromView(config_.queue),
        bytesFromView(config_.consumerTag),
        0, 0, 0,
        emptyTable());
    if (!ok)
    {
        throw makeRabbitExceptionFromReply(amqp_get_rpc_reply(conn_.get()),
                                           "amqp_basic_consume");
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        consumerTag_ = ok->consumer_tag.len && ok->consumer_tag.bytes
                           ? bytesToString(ok->consumer_tag)
                           : config_.consumerTag;
    }
    consuming_.store(true, std::memory_order_relaxed);
}

void RabbitConsumerImpl::markConnectionLost(const RabbitException &error)
{
    // Poll thread only. Unacked deliveries are not settled here: their
    // delivery tags belong to the dead channel, and the broker redelivers
    // them on the new connection. Queued declares are failed (their
    // callers must not hang through an outage); controlClosed_ is reset
    // after a successful reconnect.
    reportError(error);
    consuming_.store(false, std::memory_order_relaxed);
    outstandingTags_.clear();
    conn_.reset();
    failQueuedControlJobs(error);
    reconnecting_.store(true, std::memory_order_relaxed);
    nextRetryAt_ = std::chrono::steady_clock::now() +
                   std::chrono::milliseconds(reconnectBackoffMs_);
    reconnectBackoffMs_ =
        (std::min)(reconnectBackoffMs_ * 2, kReconnectMaxBackoffMs);
}

bool RabbitConsumerImpl::tryReconnectConsume()
{
    try
    {
        RabbitConnection conn = openConnection(config_.connection);
        openChannel(conn.get(), kConsumeChannel);
        conn_ = std::move(conn);
        setupConsumeOnConnection();
        return true;
    }
    catch (const RabbitException &e)
    {
        LOG_ERROR << "rabbitmq consumer reconnect attempt failed: "
                  << e.what();
        return false;
    }
    catch (const std::exception &e)
    {
        LOG_ERROR << "rabbitmq consumer reconnect attempt failed: "
                  << e.what();
        return false;
    }
}

bool RabbitConsumerImpl::reconnectTick()
{
    if (cancelRequested_.load(std::memory_order_relaxed))
    {
        closeConnectionFromOwner();
        return false;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now < nextRetryAt_)
    {
        // Bounded slices keep stop() responsive without busy-spinning.
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
        return true;
    }
    if (tryReconnectConsume())
    {
        reconnecting_.store(false, std::memory_order_relaxed);
        reconnectBackoffMs_ = kReconnectInitialBackoffMs;
        outstandingTags_.clear();
        {
            std::lock_guard<std::mutex> lock(controlMutex_);
            controlClosed_ = false;
        }
        LOG_WARN << "rabbitmq consumer reconnected";
        return true;
    }
    nextRetryAt_ = std::chrono::steady_clock::now() +
                   std::chrono::milliseconds(reconnectBackoffMs_);
    reconnectBackoffMs_ =
        (std::min)(reconnectBackoffMs_ * 2, kReconnectMaxBackoffMs);
    return true;
}

void RabbitConsumerImpl::reportError(const RabbitException &error)
{
    RabbitExceptionCallback callback;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        callback = errorCallback_;
    }
    if (callback)
    {
        try
        {
            callback(error);
        }
        catch (const std::exception &e)
        {
            LOG_ERROR << "rabbitmq error callback threw: " << e.what();
        }
        catch (...)
        {
            LOG_ERROR << "rabbitmq error callback threw unknown exception";
        }
    }
}

void RabbitConsumerImpl::start(RabbitMessageCallback &&callback)
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopped_)
        {
            throw RabbitException(
                RabbitErrorCode::kInternalError,
                "rabbitmq consumer is stopped (terminal); create a "
                "new RabbitConsumer to consume again");
        }
        if (fatal_)
        {
            throw RabbitException(
                RabbitErrorCode::kConnectionClosed,
                "rabbitmq consumer hit a fatal error during setup; "
                "create a new RabbitConsumer",
                true);
        }
        if (started_)
        {
            throw RabbitException(RabbitErrorCode::kInternalError,
                                  "rabbitmq consumer already started");
        }
        messageCallback_ = std::move(callback);
        started_ = true;
    }
    try
    {
        setupConsumeOnConnection();
    }
    catch (...)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        started_ = false;
        messageCallback_ = nullptr;
        fatal_ = true;
        consuming_.store(false, std::memory_order_relaxed);
        throw;
    }
    *stopFlag_ = false;
    cancelRequested_.store(false, std::memory_order_relaxed);
    try
    {
        auto stopFlag = stopFlag_;
        pollThread_ = std::thread(
            [weak = weak_from_this(), stopFlag]() {
                while (!stopFlag->load())
                {
                    auto self = weak.lock();
                    if (!self)
                    {
                        break;
                    }
                    if (!self->pollTick())
                    {
                        break;
                    }
                }
            });
        pollThreadId_ = pollThread_.get_id();
    }
    catch (const std::exception &e)
    {
        markFatal();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            started_ = false;
        }
        consuming_.store(false, std::memory_order_relaxed);
        throw RabbitException(
            RabbitErrorCode::kInternalError,
            std::string("failed to start rabbitmq poll thread: ") +
                e.what());
    }
}

void RabbitConsumerImpl::stop()
{
    const bool onPoll = onPollThread();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopped_ = true;
    }
    cancelRequested_.store(true, std::memory_order_relaxed);
    if (onPoll)
    {
        pollDetached_.store(true, std::memory_order_relaxed);
        if (pollThread_.joinable())
        {
            pollThread_.detach();
        }
        return;
    }
    if (pollThread_.joinable())
    {
        pollThread_.join();
        return;
    }
    if (pollDetached_.load(std::memory_order_relaxed))
    {
        for (int i = 0;
             i < 10000 &&
             !connClosed_.load(std::memory_order_relaxed);
             ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (!connClosed_.load(std::memory_order_relaxed))
        {
            LOG_ERROR << "rabbitmq consumer: stop() timed out waiting "
                         "for the detached poll thread to close the "
                         "connection (a poll-thread callback may be "
                         "blocked); the connection is left to the "
                         "destructor";
        }
        return;
    }
    closeConnectionFromOwner();
}

void RabbitConsumerImpl::closeConnectionFromOwner()
{
    if (connClosed_.exchange(true, std::memory_order_relaxed))
    {
        return;
    }
    if (!conn_.get())
    {
        return;
    }
    failQueuedControlJobs(RabbitException(
        RabbitErrorCode::kConnectionClosed,
        "rabbitmq consumer closed with declares/qos still queued",
        true));
    if (consuming_.exchange(false, std::memory_order_relaxed))
    {
        std::string tag;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            tag = consumerTag_;
        }
        (void)amqp_basic_cancel(conn_.get(), kConsumeChannel,
                                bytesFromView(tag));
    }
    closeChannelAndConnection(conn_.get(), kConsumeChannel);
}

bool RabbitConsumerImpl::enqueueControl(const ControlJobPtr &job)
{
    std::lock_guard<std::mutex> lock(controlMutex_);
    if (controlClosed_ || controlQueue_.size() >= 10000)
    {
        return false;
    }
    controlQueue_.push(job);
    return true;
}

void RabbitConsumerImpl::failQueuedControlJobs(const RabbitException &error)
{
    std::queue<ControlJobPtr> pending;
    {
        std::lock_guard<std::mutex> lock(controlMutex_);
        controlClosed_ = true;
        pending.swap(controlQueue_);
    }
    while (!pending.empty())
    {
        const ControlJobPtr &job = pending.front();
        auto errorPtr = std::make_exception_ptr(error);
        if (job->kind == ControlJob::Kind::kDeclareQueue)
        {
            job->queuePromise.set_exception(errorPtr);
        }
        else
        {
            job->voidPromise.set_exception(errorPtr);
        }
        pending.pop();
    }
}

void RabbitConsumerImpl::enqueueAck(AckKind kind,
                                    uint64_t deliveryTag,
                                    bool multiple,
                                    bool requeue)
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopped_ || fatal_ ||
            reconnecting_.load(std::memory_order_relaxed))
        {
            LOG_WARN << "rabbitmq consumer: ack/nack dropped while the "
                        "consumer is stopped, dead, or reconnecting "
                        "(deliveryTag="
                     << deliveryTag << ")";
            return;
        }
    }
    if (deliveryTag == 0)
    {
        LOG_WARN << "rabbitmq consumer: ack/nack with deliveryTag 0 "
                    "dropped (no such delivery on this channel)";
        return;
    }
    AckRequest request;
    request.kind = kind;
    request.deliveryTag = deliveryTag;
    request.multiple = multiple;
    request.requeue = requeue;
    {
        std::lock_guard<std::mutex> lock(ackMutex_);
        if (ackQueue_.size() >= 100000)
        {
            LOG_WARN << "rabbitmq consumer: ack/nack queue full, dropping "
                        "ack/nack (deliveryTag="
                     << deliveryTag
                     << "); the delivery will be redelivered";
            return;
        }
        ackQueue_.push(request);
    }
}

void RabbitConsumerImpl::ack(const RabbitMessage &message)
{
    ack(message.deliveryTag);
}
void RabbitConsumerImpl::ack(uint64_t deliveryTag)
{
    enqueueAck(AckKind::kAck, deliveryTag, false,
               false);
}
void RabbitConsumerImpl::nack(const RabbitMessage &message,
                              bool requeue,
                              bool multiple)
{
    nack(message.deliveryTag, requeue, multiple);
}
void RabbitConsumerImpl::nack(uint64_t deliveryTag,
                              bool requeue,
                              bool multiple)
{
    enqueueAck(AckKind::kNack, deliveryTag, multiple, requeue);
}
void RabbitConsumerImpl::reject(const RabbitMessage &message, bool requeue)
{
    enqueueAck(AckKind::kReject, message.deliveryTag,
               false, requeue);
}

void RabbitConsumerImpl::drainAckQueue()
{
    std::queue<AckRequest> pending;
    {
        std::lock_guard<std::mutex> lock(ackMutex_);
        pending.swap(ackQueue_);
    }
    while (!pending.empty())
    {
        const AckRequest request = pending.front();
        pending.pop();
        if (outstandingTags_.find(request.deliveryTag) ==
            outstandingTags_.end())
        {
            LOG_WARN << "rabbitmq consumer: dropping ack/nack for "
                        "unknown deliveryTag "
                     << request.deliveryTag
                     << " (already settled or foreign to this channel)";
            continue;
        }
        if (request.multiple)
        {
            for (auto it = outstandingTags_.begin();
                 it != outstandingTags_.end();)
            {
                if (*it <= request.deliveryTag)
                {
                    it = outstandingTags_.erase(it);
                }
                else
                {
                    ++it;
                }
            }
        }
        else
        {
            outstandingTags_.erase(request.deliveryTag);
        }
        int status = AMQP_STATUS_OK;
        switch (request.kind)
        {
            case AckKind::kAck:
                status = amqp_basic_ack(conn_.get(), kConsumeChannel,
                                        request.deliveryTag,
                                        request.multiple ? 1 : 0);
                break;
            case AckKind::kNack:
                status = amqp_basic_nack(conn_.get(), kConsumeChannel,
                                         request.deliveryTag,
                                         request.multiple ? 1 : 0,
                                         request.requeue ? 1 : 0);
                break;
            case AckKind::kReject:
                status = amqp_basic_reject(
                    conn_.get(), kConsumeChannel, request.deliveryTag,
                    request.requeue ? 1 : 0);
                break;
        }
        if (status != AMQP_STATUS_OK)
        {
            LOG_ERROR << makeRabbitExceptionFromStatus(
                             status, "amqp_basic_ack/nack")
                             .what()
                      << " (deliveryTag=" << request.deliveryTag << ")";
        }
    }
}

void RabbitConsumerImpl::setPrefetchCount(uint16_t prefetchCount)
{
    bool running = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopped_ || fatal_ ||
            reconnecting_.load(std::memory_order_relaxed))
        {
            LOG_WARN << "rabbitmq consumer: setPrefetchCount on a "
                        "stopped/dead/reconnecting consumer ignored";
            return;
        }
        prefetch_ = prefetchCount;
        running = started_;
    }
    if (!running)
    {
        return;
    }
    auto job = std::make_shared<ControlJob>();
    job->kind = ControlJob::Kind::kQos;
    job->prefetchCount = prefetchCount;
    if (!enqueueControl(job))
    {
        LOG_WARN << "rabbitmq consumer: setPrefetchCount dropped, "
                    "consumer is closing";
    }
}

bool RabbitConsumerImpl::pollTick()
{
    if (reconnecting_.load(std::memory_order_relaxed))
    {
        return reconnectTick();
    }
    drainAckQueue();
    drainControlQueue();
    if (cancelRequested_.load(std::memory_order_relaxed))
    {
        closeConnectionFromOwner();
        return false;
    }
    amqp_envelope_t envelope{};
    struct timeval tv;
    tv.tv_sec = config_.pollTimeoutMs / 1000;
    tv.tv_usec = (config_.pollTimeoutMs % 1000) * 1000;
    amqp_rpc_reply_t reply =
        amqp_consume_message(conn_.get(), &envelope, &tv, 0);
    if (reply.reply_type == AMQP_RESPONSE_LIBRARY_EXCEPTION &&
        reply.library_error == AMQP_STATUS_TIMEOUT)
    {
        return true;
    }
    if (reply.reply_type == AMQP_RESPONSE_LIBRARY_EXCEPTION &&
        reply.library_error == AMQP_STATUS_UNEXPECTED_STATE)
    {
        amqp_frame_t frame{};
        struct timeval zeroTv;
        zeroTv.tv_sec = 0;
        zeroTv.tv_usec = 0;
        int frameStatus = amqp_simple_wait_frame_noblock(
            conn_.get(), &frame, &zeroTv);
        if (frameStatus == AMQP_STATUS_OK &&
            frame.frame_type == AMQP_FRAME_METHOD &&
            frame.payload.method.id == AMQP_BASIC_CANCEL_METHOD)
        {
            const auto *decoded = static_cast<const amqp_basic_cancel_t *>(
                frame.payload.method.decoded);
            auto error = RabbitException(
                RabbitErrorCode::kConsumerError,
                std::string("rabbitmq broker cancelled the consumer") +
                    (decoded ? " tag=" +
                                   bytesToString(decoded->consumer_tag)
                             : ""));
            LOG_ERROR << error.what();
            markFatal();
            consuming_.store(false, std::memory_order_relaxed);
            reportError(error);
            closeConnectionFromOwner();
            return false;
        }
        LOG_DEBUG << "rabbitmq consumer: non-deliver frame received "
                     "during consume (ignored)";
        return true;
    }
    if (reply.reply_type != AMQP_RESPONSE_NORMAL)
    {
        auto error = makeRabbitExceptionFromReply(reply, "consume poll");
        LOG_ERROR << error.what();
        if (reply.reply_type == AMQP_RESPONSE_LIBRARY_EXCEPTION &&
            config_.autoReconnect)
        {
            // Socket/connection loss: reconnect with bounded backoff
            // instead of dying. Server exceptions (channel errors such as
            // precondition failures) stay fatal below, since reconnecting
            // would deterministically replay the same failure. With
            // autoReconnect disabled this also falls through to fatal.
            markConnectionLost(error);
            return true;
        }
        markFatal();
        consuming_.store(false, std::memory_order_relaxed);
        reportError(error);
        closeConnectionFromOwner();
        return false;
    }
    RabbitMessage message;
    message.exchange = bytesToString(envelope.exchange);
    message.routingKey = bytesToString(envelope.routing_key);
    message.queue = config_.queue;
    message.consumerTag = bytesToString(envelope.consumer_tag);
    message.deliveryTag = envelope.delivery_tag;
    message.redelivered = envelope.redelivered != 0;
    message.body = bytesToString(envelope.message.body);
    {
        const amqp_basic_properties_t &props = envelope.message.properties;
        const amqp_flags_t flags = props._flags;
        if (flags & AMQP_BASIC_CONTENT_TYPE_FLAG)
        {
            message.contentType = bytesToString(props.content_type);
        }
        if (flags & AMQP_BASIC_MESSAGE_ID_FLAG)
        {
            message.messageId = bytesToString(props.message_id);
        }
        if (flags & AMQP_BASIC_CORRELATION_ID_FLAG)
        {
            message.correlationId =
                bytesToString(props.correlation_id);
        }
        if (flags & AMQP_BASIC_REPLY_TO_FLAG)
        {
            message.replyTo = bytesToString(props.reply_to);
        }
        if (flags & AMQP_BASIC_EXPIRATION_FLAG)
        {
            message.expiration = bytesToString(props.expiration);
        }
        if (flags & AMQP_BASIC_TYPE_FLAG)
        {
            message.type = bytesToString(props.type);
        }
        if (flags & AMQP_BASIC_USER_ID_FLAG)
        {
            message.userId = bytesToString(props.user_id);
        }
        if (flags & AMQP_BASIC_APP_ID_FLAG)
        {
            message.appId = bytesToString(props.app_id);
        }
        if (flags & AMQP_BASIC_TIMESTAMP_FLAG)
        {
            message.timestampMs =
                static_cast<uint64_t>(props.timestamp) * 1000ULL;
        }
        if (flags & AMQP_BASIC_DELIVERY_MODE_FLAG)
        {
            message.deliveryMode = props.delivery_mode;
        }
        if (flags & AMQP_BASIC_PRIORITY_FLAG)
        {
            message.priority = props.priority;
        }
        if (flags & AMQP_BASIC_HEADERS_FLAG)
        {
            message.headers = headersFromTable(props.headers);
        }
    }
    amqp_destroy_envelope(&envelope);

    if (cancelRequested_.load(std::memory_order_relaxed))
    {
        LOG_DEBUG << "rabbitmq consumer: discarding in-flight "
                     "deliveryTag="
                  << message.deliveryTag
                  << " because stop() was requested";
        closeConnectionFromOwner();
        return false;
    }
    outstandingTags_.insert(message.deliveryTag);
    deliverMessage(std::move(message));
    drainAckQueue();
    return true;
}

void RabbitConsumerImpl::deliverMessage(RabbitMessage &&message)
{
    RabbitMessageCallback callback;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        callback = messageCallback_;
    }
    if (!callback)
    {
        LOG_WARN << "rabbitmq consumer: message with no callback "
                    "registered left unacked (deliveryTag="
                 << message.deliveryTag << ")";
        return;
    }
    if (loop_)
    {
        const bool ackOnSuccess = config_.ackOnCallbackSuccess;
        const bool requeueOnThrow = config_.requeueOnCallbackThrow;
        const uint64_t tag = message.deliveryTag;
        loop_->queueInLoop(
            [weak = weak_from_this(), callback = std::move(callback),
             message = std::move(message),
             ackOnSuccess, requeueOnThrow, tag]() mutable {
                auto self = weak.lock();
                bool threw = false;
                try
                {
                    callback(message);
                }
                catch (const std::exception &e)
                {
                    threw = true;
                    LOG_ERROR << "rabbitmq message callback threw: "
                              << e.what();
                }
                catch (...)
                {
                    threw = true;
                    LOG_ERROR << "rabbitmq message callback threw "
                                 "unknown exception";
                }
                if (self && ackOnSuccess)
                {
                    if (threw)
                    {
                        self->enqueueAck(AckKind::kNack, tag,
                                         false,
                                         requeueOnThrow);
                    }
                    else
                    {
                        self->enqueueAck(AckKind::kAck, tag,
                                         false,
                                         false);
                    }
                }
            });
        return;
    }
    bool threw = false;
    try
    {
        callback(message);
    }
    catch (const std::exception &e)
    {
        threw = true;
        LOG_ERROR << "rabbitmq message callback threw: " << e.what();
    }
    catch (...)
    {
        threw = true;
        LOG_ERROR << "rabbitmq message callback threw unknown exception";
    }
    if (config_.ackOnCallbackSuccess)
    {
        enqueueAck(threw ? AckKind::kNack : AckKind::kAck,
                   message.deliveryTag, false,
                   threw ? config_.requeueOnCallbackThrow : false);
    }
}
RabbitQueueDeclareResponse RabbitConsumerImpl::doDeclareQueue(
    const std::string &name,
    bool durable,
    bool exclusive,
    bool autoDelete,
    const std::map<std::string, RabbitHeaderValue> &arguments)
{
    if (name.empty())
    {
        throw RabbitException(RabbitErrorCode::kInvalidArgument,
                              "rabbitmq queue name must be non-empty");
    }
    std::vector<amqp_table_entry_t> argEntries;
    amqp_table_t args = buildTable(arguments, argEntries);
    amqp_queue_declare_ok_t *ok = amqp_queue_declare(
        conn_.get(), kConsumeChannel, bytesFromView(name),
        0, durable ? 1 : 0, exclusive ? 1 : 0,
        autoDelete ? 1 : 0, args);
    if (!ok)
    {
        throw makeRabbitExceptionFromReply(amqp_get_rpc_reply(conn_.get()),
                                           "amqp_queue_declare");
    }
    RabbitQueueDeclareResponse result;
    result.name = bytesToString(ok->queue);
    result.messageCount = ok->message_count;
    result.consumerCount = ok->consumer_count;
    return result;
}

void RabbitConsumerImpl::doDeclareExchange(const std::string &name,
                                           const std::string &type,
                                           bool durable,
                                           bool autoDelete,
                                           bool internal)
{
    if (name.empty())
    {
        throw RabbitException(RabbitErrorCode::kInvalidArgument,
                              "rabbitmq exchange name must be non-empty");
    }
    if (!isValidExchangeTypeName(type))
    {
        throw RabbitException(
            RabbitErrorCode::kInvalidArgument,
            "rabbitmq exchange type must be direct|fanout|topic|"
            "headers|x-consistent-hash|x-message-deduplication, got: " +
                type);
    }
    checkOkResult(
        amqp_exchange_declare(conn_.get(), kConsumeChannel,
                              bytesFromView(name), bytesFromView(type),
                              0, durable ? 1 : 0, autoDelete ? 1 : 0,
                              internal ? 1 : 0, emptyTable()),
        conn_.get(), "amqp_exchange_declare");
}

void RabbitConsumerImpl::doBindQueue(const std::string &queue,
                                     const std::string &exchange,
                                     const std::string &routingKey)
{
    if (queue.empty() || exchange.empty())
    {
        throw RabbitException(
            RabbitErrorCode::kInvalidArgument,
            "rabbitmq bindQueue requires non-empty queue and exchange");
    }
    checkOkResult(amqp_queue_bind(conn_.get(), kConsumeChannel,
                                  bytesFromView(queue),
                                  bytesFromView(exchange),
                                  bytesFromView(routingKey), emptyTable()),
                  conn_.get(), "amqp_queue_bind");
}

void RabbitConsumerImpl::doApplyQos(uint16_t prefetchCount)
{
    checkOkResult(amqp_basic_qos(conn_.get(), kConsumeChannel, 0,
                                 prefetchCount, 0),
                  conn_.get(), "amqp_basic_qos");
}

void RabbitConsumerImpl::executeControlJob(const ControlJobPtr &job)
{
    try
    {
        switch (job->kind)
        {
            case ControlJob::Kind::kDeclareQueue:
            {
                RabbitQueueDeclareResponse result = doDeclareQueue(
                    job->name, job->durable, job->exclusive,
                    job->autoDelete, job->arguments);
                job->queueResult = result;
                job->queuePromise.set_value(result);
                break;
            }
            case ControlJob::Kind::kDeclareExchange:
                doDeclareExchange(job->name, job->exchangeType,
                                  job->durable, job->autoDelete,
                                  job->internal);
                job->voidPromise.set_value();
                break;
            case ControlJob::Kind::kBindQueue:
                doBindQueue(job->name, job->exchange, job->routingKey);
                job->voidPromise.set_value();
                break;
            case ControlJob::Kind::kQos:
                doApplyQos(job->prefetchCount);
                job->voidPromise.set_value();
                break;
        }
    }
    catch (const RabbitException &e)
    {
        LOG_ERROR << e.what();
        reportError(e);
        if (job->kind == ControlJob::Kind::kDeclareQueue)
        {
            job->queuePromise.set_exception(std::current_exception());
        }
        else
        {
            job->voidPromise.set_exception(std::current_exception());
        }
    }
    catch (...)
    {
        if (job->kind == ControlJob::Kind::kDeclareQueue)
        {
            job->queuePromise.set_exception(std::current_exception());
        }
        else
        {
            job->voidPromise.set_exception(std::current_exception());
        }
    }
}

void RabbitConsumerImpl::drainControlQueue()
{
    std::queue<ControlJobPtr> pending;
    {
        std::lock_guard<std::mutex> lock(controlMutex_);
        pending.swap(controlQueue_);
    }
    while (!pending.empty())
    {
        executeControlJob(pending.front());
        pending.pop();
    }
}

RabbitQueueDeclareResponse RabbitConsumerImpl::declareQueue(
    const std::string &name,
    bool durable,
    bool exclusive,
    bool autoDelete,
    const std::map<std::string, RabbitHeaderValue> &arguments)
{
    bool running = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (fatal_)
        {
            throw RabbitException(RabbitErrorCode::kConnectionClosed,
                                  "rabbitmq consumer is dead (fatal "
                                  "error); create a new RabbitConsumer",
                                  true);
        }
        if (stopped_)
        {
            throw RabbitException(RabbitErrorCode::kInternalError,
                                  "rabbitmq consumer is stopped");
        }
        if (reconnecting_.load(std::memory_order_relaxed))
        {
            throw RabbitException(RabbitErrorCode::kConnectionClosed,
                                  "rabbitmq consumer connection is lost; "
                                  "retry after reconnect",
                                  true);
        }
        running = started_;
    }
    if (onPollThread() || !running)
    {
        return doDeclareQueue(name, durable, exclusive, autoDelete,
                              arguments);
    }
    auto job = std::make_shared<ControlJob>();
    job->kind = ControlJob::Kind::kDeclareQueue;
    job->name = name;
    job->durable = durable;
    job->exclusive = exclusive;
    job->autoDelete = autoDelete;
    job->arguments = arguments;
    auto future = job->queuePromise.get_future();
    if (!enqueueControl(job))
    {
        throw RabbitException(
            RabbitErrorCode::kConnectionClosed,
            "rabbitmq consumer closed before the declare was queued",
            true);
    }
    future.get();
    return job->queueResult;
}

void RabbitConsumerImpl::declareExchange(const std::string &name,
                                         RabbitExchangeType type,
                                         bool durable,
                                         bool autoDelete,
                                         bool internal)
{
    bool running = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (fatal_)
        {
            throw RabbitException(RabbitErrorCode::kConnectionClosed,
                                  "rabbitmq consumer is dead (fatal "
                                  "error); create a new RabbitConsumer",
                                  true);
        }
        if (stopped_)
        {
            throw RabbitException(RabbitErrorCode::kInternalError,
                                  "rabbitmq consumer is stopped");
        }
        if (reconnecting_.load(std::memory_order_relaxed))
        {
            throw RabbitException(RabbitErrorCode::kConnectionClosed,
                                  "rabbitmq consumer connection is lost; "
                                  "retry after reconnect",
                                  true);
        }
        running = started_;
    }
    if (onPollThread() || !running)
    {
        doDeclareExchange(name, rabbitExchangeTypeName(type), durable,
                          autoDelete, internal);
        return;
    }
    auto job = std::make_shared<ControlJob>();
    job->kind = ControlJob::Kind::kDeclareExchange;
    job->name = name;
    job->exchangeType = rabbitExchangeTypeName(type);
    job->durable = durable;
    job->autoDelete = autoDelete;
    job->internal = internal;
    auto future = job->voidPromise.get_future();
    if (!enqueueControl(job))
    {
        throw RabbitException(
            RabbitErrorCode::kConnectionClosed,
            "rabbitmq consumer closed before the declare was queued",
            true);
    }
    future.get();
}

void RabbitConsumerImpl::bindQueue(const std::string &queue,
                                   const std::string &exchange,
                                   const std::string &routingKey)
{
    bool running = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (fatal_)
        {
            throw RabbitException(RabbitErrorCode::kConnectionClosed,
                                  "rabbitmq consumer is dead (fatal "
                                  "error); create a new RabbitConsumer",
                                  true);
        }
        if (stopped_)
        {
            throw RabbitException(RabbitErrorCode::kInternalError,
                                  "rabbitmq consumer is stopped");
        }
        if (reconnecting_.load(std::memory_order_relaxed))
        {
            throw RabbitException(RabbitErrorCode::kConnectionClosed,
                                  "rabbitmq consumer connection is lost; "
                                  "retry after reconnect",
                                  true);
        }
        running = started_;
    }
    if (onPollThread() || !running)
    {
        doBindQueue(queue, exchange, routingKey);
        return;
    }
    auto job = std::make_shared<ControlJob>();
    job->kind = ControlJob::Kind::kBindQueue;
    job->name = queue;
    job->exchange = exchange;
    job->routingKey = routingKey;
    auto future = job->voidPromise.get_future();
    if (!enqueueControl(job))
    {
        throw RabbitException(
            RabbitErrorCode::kConnectionClosed,
            "rabbitmq consumer closed before the declare was queued",
            true);
    }
    future.get();
}

void RabbitConsumerImpl::setErrorCallback(RabbitExceptionCallback callback)
{
    std::lock_guard<std::mutex> lock(mutex_);
    errorCallback_ = std::move(callback);
}
}
}
