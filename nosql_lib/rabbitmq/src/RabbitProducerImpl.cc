#include "RabbitProducerImpl.h"

#include <ultrantor/utils/Logger.h>
#include <algorithm>
#include <sys/time.h>
#include <ctime>
#include <utility>

namespace drogon
{
namespace nosql
{
using namespace rabbit_internal;

std::shared_ptr<RabbitProducer> RabbitProducer::newRabbitProducer(
    const RabbitProducerConfig &config)
{
    auto impl = std::make_shared<RabbitProducerImpl>(config);
    impl->startIoThread();
    return impl;
}

RabbitProducerImpl::RabbitProducerImpl(const RabbitProducerConfig &config)
    : config_(config)
{
    if (config.ioPollTimeoutMs <= 0)
    {
        throw RabbitException(
            RabbitErrorCode::kInvalidArgument,
            "rabbitmq producer ioPollTimeoutMs must be > 0");
    }
    if (config.confirmTimeoutMs < 0 || config.shutdownConfirmWaitMs < 0)
    {
        throw RabbitException(
            RabbitErrorCode::kInvalidArgument,
            "rabbitmq producer confirm/shutdown timeouts must be >= 0");
    }
    if (config.mandatory && !config.publisherConfirms)
    {
        // basic.return carries no sequence number, so an unroutable return
        // cannot be attributed to a specific publish; without confirms the
        // result callback already fired (returned=false) when the publish
        // was written, before any return can arrive. Unroutable messages
        // therefore report success (returned=false) in this mode.
        LOG_WARN << "rabbitmq producer: mandatory=true without "
                    "publisherConfirms: basic.return cannot be attributed "
                    "to a specific publish and unroutable messages report "
                    "success (returned=false); enable publisherConfirms "
                    "for accurate mandatory-publish results";
    }
    RabbitConnection conn = openConnection(config.connection);
    openChannel(conn.get(), kPublishChannel);
    if (config.publisherConfirms)
    {
        checkOkResult(amqp_confirm_select(conn.get(), kPublishChannel),
                      conn.get(), "amqp_confirm_select");
    }
    conn_ = std::move(conn);
}

void RabbitProducerImpl::startIoThread()
{
    if (ioThread_.joinable())
    {
        return;
    }
    try
    {
        auto stopFlag = stopIo_;
        ioThread_ = std::thread(
            [weak = weak_from_this(), stopFlag]() {
                while (!stopFlag->load())
                {
                    auto self = weak.lock();
                    if (!self)
                    {
                        break;
                    }
                    if (!self->ioTick())
                    {
                        break;
                    }
                }
            });
    }
    catch (const std::exception &e)
    {
        throw RabbitException(
            RabbitErrorCode::kInternalError,
            std::string("failed to start rabbitmq producer io thread: ") +
                e.what());
    }
}

RabbitProducerImpl::~RabbitProducerImpl()
{
    close();
}

void RabbitProducerImpl::close()
{
    const bool onIoThread = ioThread_.joinable() &&
                            ioThread_.get_id() == std::this_thread::get_id();
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        if (closeRequested_)
        {
            if (onIoThread)
            {
                return;
            }
        }
        else
        {
            closeRequested_ = true;
            const int64_t nowMs = std::chrono::duration_cast<
                                      std::chrono::milliseconds>(
                                      std::chrono::steady_clock::now()
                                          .time_since_epoch())
                                      .count();
            shutdownDeadlineMs_.store(
                nowMs + config_.shutdownConfirmWaitMs,
                std::memory_order_relaxed);
        }
    }
    closed_.store(true, std::memory_order_relaxed);
    queueCv_.notify_all();
    if (ioThread_.joinable())
    {
        if (onIoThread)
        {
            ioThread_.detach();
            return;
        }
        ioThread_.join();
    }
    {
        std::lock_guard<std::mutex> lock(adminMutex_);
        adminConn_.reset();
    }
}

void RabbitProducerImpl::publish(const std::string &exchange,
                                 const std::string &routingKey,
                                 std::string_view body,
                                 const RabbitPublishProperties &properties,
                                 RabbitPublishResultCallback &&resultCallback,
                                 RabbitExceptionCallback &&exceptionCallback)
{
    auto failSync = [&exceptionCallback](const RabbitException &error) {
        if (exceptionCallback)
        {
            exceptionCallback(error);
        }
    };
    if (properties.priority < -1 || properties.priority > 9)
    {
        failSync(RabbitException(
            RabbitErrorCode::kInvalidArgument,
            "rabbitmq publish priority must be -1 (absent) or 0..9"));
        return;
    }
    auto job = std::make_shared<PublishJob>();
    job->exchange = exchange;
    job->routingKey = routingKey;
    job->body.assign(body.data(), body.size());
    job->properties = properties;
    if (!job->properties.messageId && config_.autoMessageId)
    {
        job->properties.messageId = makeAutoId("drogon-msg");
    }
    if (!job->properties.correlationId && config_.autoCorrelationId)
    {
        job->properties.correlationId = makeAutoId("drogon-corr");
    }
    job->resultCallback = std::move(resultCallback);
    job->exceptionCallback = std::move(exceptionCallback);
    std::optional<RabbitException> syncError;
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        if (dead_.load(std::memory_order_relaxed))
        {
            syncError = RabbitException(
                RabbitErrorCode::kConnection,
                "rabbitmq producer connection is dead; create a new "
                "RabbitProducer",
                true);
        }
        else if (closeRequested_)
        {
            syncError = RabbitException(RabbitErrorCode::kInternalError,
                                        "rabbitmq producer is closed");
        }
        else if (config_.maxInFlight > 0 &&
                 inFlight_.load(std::memory_order_relaxed) >=
                     static_cast<int64_t>(config_.maxInFlight))
        {
            syncError = RabbitException(
                RabbitErrorCode::kQueueFull,
                "rabbitmq producer maxInFlight reached", true);
        }
        else if (config_.maxQueuedBytes > 0 &&
                 queuedBytes_.load(std::memory_order_relaxed) +
                         static_cast<int64_t>(job->body.size()) >
                     static_cast<int64_t>(config_.maxQueuedBytes))
        {
            syncError = RabbitException(
                RabbitErrorCode::kQueueFull,
                "rabbitmq producer maxQueuedBytes reached", true);
        }
        else
        {
            inFlight_.fetch_add(1, std::memory_order_relaxed);
            queuedBytes_.fetch_add(static_cast<int64_t>(job->body.size()),
                                   std::memory_order_relaxed);
            jobQueue_.push_back(job);
        }
    }
    if (syncError)
    {
        failSync(*syncError);
        return;
    }
    queueCv_.notify_one();
}

bool RabbitProducerImpl::ioTick()
{
    if (reconnecting_.load(std::memory_order_relaxed))
    {
        return reconnectTick();
    }
    bool alive = drainJobQueue();
    if (alive)
    {
        alive = pollConfirmFrame();
    }
    if (alive)
    {
        expireConfirms();
    }
    if (reconnecting_.load(std::memory_order_relaxed))
    {
        return true;
    }
    bool closeRequested = false;
    bool queueEmpty = false;
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        closeRequested = closeRequested_;
        queueEmpty = jobQueue_.empty();
    }
    if (alive && queueEmpty && pending_.empty() && !closeRequested)
    {
        // Publish-only mode (confirms and mandatory both off):
        // pollConfirmFrame() never reads in this mode, and librabbitmq
        // exchanges AMQP heartbeat frames only from inside its frame-wait
        // path — so without this the broker silently kills the idle
        // connection after 2x heartbeatSeconds. A zero-timeout frame wait
        // per tick sends our heartbeat when due, consumes the broker's,
        // and surfaces broker-side closes without adding publish latency
        // (it never blocks; new jobs still wake the cv below). Busy
        // publishers keep the connection alive through publish traffic;
        // a dead broker is then caught by amqp_basic_publish's own
        // heartbeat check on the next write.
        if (!config_.publisherConfirms && !config_.mandatory)
        {
            const bool idleAlive = pollIdleHeartbeat();
            if (!idleAlive)
            {
                // markConnectionLost() already ran: either reconnecting_
                // is set (stay alive; the next tick reconnects) or dead_
                // is set (terminal: let ioTick exit).
                if (!reconnecting_.load(std::memory_order_relaxed))
                {
                    return false;
                }
                return true;
            }
        }
        std::unique_lock<std::mutex> lock(queueMutex_);
        queueCv_.wait_for(
            lock,
            std::chrono::milliseconds((std::max)(1, config_.ioPollTimeoutMs)),
            [this]() { return closeRequested_ || !jobQueue_.empty(); });
        return alive;
    }
    if (closeRequested)
    {
        const int64_t nowMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count();
        const int64_t deadline =
            shutdownDeadlineMs_.load(std::memory_order_relaxed);
        if (queueEmpty && pending_.empty())
        {
            closeChannelAndConnection(conn_.get(), kPublishChannel);
            return false;
        }
        if (nowMs >= deadline)
        {
            failQueuedJobs(RabbitException(
                RabbitErrorCode::kConnection,
                "rabbitmq producer closed before the publish was "
                "written",
                true));
            failAllPending(RabbitException(
                RabbitErrorCode::kConfirmTimeout,
                "rabbitmq producer closed with a publisher-confirm "
                "outstanding (the message may already be routed; a "
                "retry can duplicate it)",
                true));
            closeChannelAndConnection(conn_.get(), kPublishChannel);
            return false;
        }
    }
    return alive;
}

bool RabbitProducerImpl::drainJobQueue()
{
    std::vector<PublishJobPtr> jobs;
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        jobs.reserve(jobQueue_.size());
        while (!jobQueue_.empty())
        {
            jobs.push_back(jobQueue_.front());
            jobQueue_.pop_front();
        }
    }
    bool alive = true;
    for (size_t i = 0; i < jobs.size(); ++i)
    {
        if (!writeJob(jobs[i]))
        {
            std::lock_guard<std::mutex> lock(queueMutex_);
            for (size_t k = jobs.size(); k > i + 1; --k)
            {
                jobQueue_.push_front(jobs[k - 1]);
            }
            alive = false;
            break;
        }
    }
    return alive;
}

bool RabbitProducerImpl::writeJob(const PublishJobPtr &job)
{
    std::vector<amqp_table_entry_t> headerEntries;
    amqp_table_entry_t stackEntries[16];
    amqp_basic_properties_t props{};
    amqp_flags_t flags = 0;
    if (job->properties.contentType)
    {
        flags |= AMQP_BASIC_CONTENT_TYPE_FLAG;
        props.content_type = bytesFromView(*job->properties.contentType);
    }
    flags |= AMQP_BASIC_DELIVERY_MODE_FLAG;
    props.delivery_mode = job->properties.persistent ? 2 : 1;
    if (!job->properties.headers.empty())
    {
        flags |= AMQP_BASIC_HEADERS_FLAG;
        if (job->properties.headers.size() <= 16)
        {
            props.headers = buildTableInto(job->properties.headers,
                                           stackEntries,
                                           16);
        }
        else
        {
            props.headers =
                buildTable(job->properties.headers, headerEntries);
        }
    }
    if (job->properties.correlationId)
    {
        flags |= AMQP_BASIC_CORRELATION_ID_FLAG;
        props.correlation_id =
            bytesFromView(*job->properties.correlationId);
    }
    if (job->properties.replyTo)
    {
        flags |= AMQP_BASIC_REPLY_TO_FLAG;
        props.reply_to = bytesFromView(*job->properties.replyTo);
    }
    if (job->properties.expiration)
    {
        flags |= AMQP_BASIC_EXPIRATION_FLAG;
        props.expiration = bytesFromView(*job->properties.expiration);
    }
    if (job->properties.messageId)
    {
        flags |= AMQP_BASIC_MESSAGE_ID_FLAG;
        props.message_id = bytesFromView(*job->properties.messageId);
    }
    if (job->properties.setTimestamp)
    {
        flags |= AMQP_BASIC_TIMESTAMP_FLAG;
        props.timestamp = static_cast<uint64_t>(std::time(nullptr));
    }
    if (job->properties.type)
    {
        flags |= AMQP_BASIC_TYPE_FLAG;
        props.type = bytesFromView(*job->properties.type);
    }
    if (job->properties.userId)
    {
        flags |= AMQP_BASIC_USER_ID_FLAG;
        props.user_id = bytesFromView(*job->properties.userId);
    }
    if (job->properties.appId)
    {
        flags |= AMQP_BASIC_APP_ID_FLAG;
        props.app_id = bytesFromView(*job->properties.appId);
    }
    if (job->properties.priority >= 0)
    {
        flags |= AMQP_BASIC_PRIORITY_FLAG;
        props.priority =
            static_cast<uint8_t>(job->properties.priority);
    }
    props._flags = flags;

    int status = amqp_basic_publish(
        conn_.get(), kPublishChannel, bytesFromView(job->exchange),
        bytesFromView(job->routingKey), config_.mandatory ? 1 : 0, 0,
        &props, bytesFromView(job->body));
    if (status != AMQP_STATUS_OK)
    {
        auto error =
            makeRabbitExceptionFromStatus(status, "amqp_basic_publish");
        completeWithError(job, error);
        markConnectionLost();
        failAllPending(error);
        return false;
    }
    if (!config_.publisherConfirms)
    {
        completeWithResult(job, false);
        return true;
    }
    job->sequenceNo = nextSeqNo_++;
    job->writtenAt = std::chrono::steady_clock::now();
    pending_.emplace(job->sequenceNo, job);
    return true;
}

bool RabbitProducerImpl::pollConfirmFrame()
{
    if (!config_.publisherConfirms && !config_.mandatory)
    {
        return true;
    }
    struct timeval tv;
    tv.tv_sec = config_.ioPollTimeoutMs / 1000;
    tv.tv_usec = (config_.ioPollTimeoutMs % 1000) * 1000;
    amqp_frame_t frame{};
    int status = amqp_simple_wait_frame_noblock(conn_.get(), &frame, &tv);
    if (status == AMQP_STATUS_TIMEOUT)
    {
        return true;
    }
    if (status != AMQP_STATUS_OK)
    {
        auto error =
            makeRabbitExceptionFromStatus(status, "wait for confirm");
        amqp_rpc_reply_t reply = amqp_get_rpc_reply(conn_.get());
        if (reply.reply_type != AMQP_RESPONSE_NORMAL)
        {
            error = makeRabbitExceptionFromReply(reply, "wait for confirm");
        }
        LOG_ERROR << error.what();
        markConnectionLost();
        failAllPending(error);
        return false;
    }
    bool alive = true;
    if (frame.frame_type == AMQP_FRAME_METHOD)
    {
        switch (frame.payload.method.id)
        {
            case AMQP_BASIC_ACK_METHOD:
                handleAckFrame(
                    static_cast<amqp_basic_ack_t *>(
                        frame.payload.method.decoded));
                break;
            case AMQP_BASIC_NACK_METHOD:
                handleNackFrame(
                    static_cast<amqp_basic_nack_t *>(
                        frame.payload.method.decoded));
                break;
            case AMQP_BASIC_RETURN_METHOD:
                handleReturnFrame(static_cast<amqp_basic_return_t *>(
                    frame.payload.method.decoded));
                break;
            case AMQP_CHANNEL_CLOSE_METHOD:
            case AMQP_CONNECTION_CLOSE_METHOD:
            {
                const bool isChannel =
                    frame.payload.method.id == AMQP_CHANNEL_CLOSE_METHOD;
                const auto *decoded =
                    static_cast<const amqp_channel_close_t *>(
                        frame.payload.method.decoded);
                auto error = makeRabbitExceptionFromReplyCode(
                    decoded->reply_code,
                    bytesToString(decoded->reply_text),
                    isChannel ? "broker closed channel"
                              : "broker closed connection");
                LOG_ERROR << error.what();
                markConnectionLost();
                failAllPending(error);
                return false;
            }
            default:
                LOG_DEBUG << "rabbitmq producer: unexpected method id "
                          << frame.payload.method.id
                          << " on publish channel (ignored)";
                break;
        }
    }
    else
    {
    }
    return alive;
}

bool RabbitProducerImpl::pollIdleHeartbeat()
{
    if (!conn_)
    {
        return true;
    }
    if (config_.connection.heartbeatSeconds <= 0)
    {
        // Heartbeats disabled: nothing to maintain. Broker-side closes in
        // this mode are still caught on the next publish (existing
        // behavior); do not poll (a zero-heartbeat connection would also
        // make rabbitmq-c emit a heartbeat frame per frame-wait).
        return true;
    }
    // Zero-timeout frame wait: wait_frame_inner sends our heartbeat when
    // next_send_heartbeat is due, consumes HEARTBEAT frames internally,
    // and returns immediately otherwise (AMQP_STATUS_TIMEOUT). A dead
    // broker surfaces as AMQP_STATUS_HEARTBEAT_TIMEOUT (nothing received
    // for 2x heartbeatSeconds; rabbitmq-c force-closes the socket) or
    // AMQP_STATUS_CONNECTION_CLOSED (EOF).
    struct timeval zeroTv;
    zeroTv.tv_sec = 0;
    zeroTv.tv_usec = 0;
    amqp_frame_t frame{};
    const int status =
        amqp_simple_wait_frame_noblock(conn_.get(), &frame, &zeroTv);
    if (status == AMQP_STATUS_TIMEOUT)
    {
        return true;
    }
    if (status != AMQP_STATUS_OK)
    {
        auto error =
            makeRabbitExceptionFromStatus(status, "idle heartbeat poll");
        amqp_rpc_reply_t reply = amqp_get_rpc_reply(conn_.get());
        if (reply.reply_type != AMQP_RESPONSE_NORMAL)
        {
            error = makeRabbitExceptionFromReply(reply, "idle heartbeat poll");
        }
        LOG_ERROR << error.what();
        markConnectionLost();
        failAllPending(error);
        return false;
    }
    if (frame.frame_type == AMQP_FRAME_METHOD &&
        (frame.payload.method.id == AMQP_CHANNEL_CLOSE_METHOD ||
         frame.payload.method.id == AMQP_CONNECTION_CLOSE_METHOD))
    {
        const bool isChannel =
            frame.payload.method.id == AMQP_CHANNEL_CLOSE_METHOD;
        const auto *decoded =
            static_cast<const amqp_channel_close_t *>(
                frame.payload.method.decoded);
        auto error = makeRabbitExceptionFromReplyCode(
            decoded->reply_code,
            bytesToString(decoded->reply_text),
            isChannel ? "broker closed channel"
                      : "broker closed connection");
        LOG_ERROR << error.what();
        markConnectionLost();
        failAllPending(error);
        return false;
    }
    // Any other frame on a silent publish channel is unexpected but
    // harmless (basic.return cannot arrive with mandatory off; ack/nack
    // cannot arrive with confirms off). Heartbeat frames never reach here
    // (consumed inside the wait).
    return true;
}

void RabbitProducerImpl::handleAckFrame(const amqp_basic_ack_t *ack)
{
    const uint64_t tag = ack->delivery_tag;
    const bool multiple = ack->multiple != 0;
    bool found = false;
    while (!pending_.empty())
    {
        auto it = pending_.begin();
        if (it->first > tag)
        {
            break;
        }
        if (!multiple && it->first != tag)
        {
            break;
        }
        found = true;
        auto job = it->second;
        pending_.erase(it);
        if (job->returned)
        {
            completeWithError(
                job,
                RabbitException(
                    RabbitErrorCode::kReturned,
                    "rabbitmq mandatory publish returned unroutable: "
                    "reply_code=" +
                        std::to_string(job->returnReplyCode) + " " +
                        job->returnReplyText + " exchange=" +
                        job->returnExchange +
                        " routingKey=" + job->returnRoutingKey));
        }
        else
        {
            completeWithResult(job, true);
        }
        if (!multiple)
        {
            break;
        }
    }
    if (!found)
    {
        LOG_WARN << "rabbitmq producer: basic.ack for unknown/late "
                    "sequence "
                 << tag << " (ignored)";
    }
}

void RabbitProducerImpl::handleNackFrame(const amqp_basic_nack_t *nack)
{
    const uint64_t tag = nack->delivery_tag;
    const bool multiple = nack->multiple != 0;
    bool found = false;
    while (!pending_.empty())
    {
        auto it = pending_.begin();
        if (it->first > tag)
        {
            break;
        }
        if (!multiple && it->first != tag)
        {
            break;
        }
        found = true;
        auto job = it->second;
        pending_.erase(it);
        completeWithError(
            job,
            RabbitException(
                RabbitErrorCode::kNacked,
                "rabbitmq broker nacked publish sequence " +
                    std::to_string(job->sequenceNo) +
                    (job->returned ? " (after basic.return)" : ""),
                true));
        if (!multiple)
        {
            break;
        }
    }
    if (!found)
    {
        LOG_WARN << "rabbitmq producer: basic.nack for unknown/late "
                    "sequence "
                 << tag << " (ignored)";
    }
}

void RabbitProducerImpl::handleReturnFrame(const amqp_basic_return_t *ret)
{
    for (auto &[seqNo, job] : pending_)
    {
        (void)seqNo;
        if (!job->returned)
        {
            job->returned = true;
            job->returnReplyCode = ret->reply_code;
            job->returnReplyText = bytesToString(ret->reply_text);
            job->returnExchange = bytesToString(ret->exchange);
            job->returnRoutingKey = bytesToString(ret->routing_key);
            return;
        }
    }
    LOG_WARN << "rabbitmq producer: basic.return (reply_code="
             << ret->reply_code << ") with no outstanding publish "
             << "to attribute it to (ignored; content frames "
             << "discarded)";
}

void RabbitProducerImpl::expireConfirms()
{
    if (config_.confirmTimeoutMs <= 0 || pending_.empty())
    {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    const auto timeout =
        std::chrono::milliseconds(config_.confirmTimeoutMs);
    std::vector<PublishJobPtr> expiredJobs;
    for (auto it = pending_.begin(); it != pending_.end();)
    {
        if (now - it->second->writtenAt > timeout)
        {
            expiredJobs.push_back(it->second);
            it = pending_.erase(it);
        }
        else
        {
            ++it;
        }
    }
    for (const auto &job : expiredJobs)
    {
        completeWithError(
            job,
            RabbitException(
                RabbitErrorCode::kConfirmTimeout,
                "rabbitmq publisher-confirm timed out for sequence " +
                    std::to_string(job->sequenceNo) +
                    " (the message may already be routed; a retry "
                    "can duplicate it)",
                true));
    }
}

void RabbitProducerImpl::failAllPending(const RabbitException &error)
{
    std::vector<PublishJobPtr> jobs;
    jobs.reserve(pending_.size());
    for (auto &[seqNo, job] : pending_)
    {
        (void)seqNo;
        jobs.push_back(job);
    }
    pending_.clear();
    for (const auto &job : jobs)
    {
        completeWithError(job, error);
    }
}

void RabbitProducerImpl::failQueuedJobs(const RabbitException &error)
{
    std::vector<PublishJobPtr> jobs;
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        jobs.reserve(jobQueue_.size());
        while (!jobQueue_.empty())
        {
            jobs.push_back(jobQueue_.front());
            jobQueue_.pop_front();
        }
    }
    for (const auto &job : jobs)
    {
        completeWithError(job, error);
    }
}

void RabbitProducerImpl::completeWithResult(const PublishJobPtr &job,
                                            bool confirmed)
{
    inFlight_.fetch_sub(1, std::memory_order_relaxed);
    queuedBytes_.fetch_sub(static_cast<int64_t>(job->body.size()),
                           std::memory_order_relaxed);
    if (!job->resultCallback)
    {
        return;
    }
    RabbitPublishResult result;
    result.confirmed = confirmed;
    result.returned = job->returned;
    result.sequenceNo = job->sequenceNo;
    result.exchange = job->exchange;
    result.routingKey = job->routingKey;
    result.messageId = job->properties.messageId.value_or("");
    result.correlationId = job->properties.correlationId.value_or("");
    try
    {
        job->resultCallback(result);
    }
    catch (const std::exception &e)
    {
        LOG_ERROR << "rabbitmq publish result callback threw: " << e.what();
    }
    catch (...)
    {
        LOG_ERROR << "rabbitmq publish result callback threw unknown "
                     "exception";
    }
}

void RabbitProducerImpl::completeWithError(const PublishJobPtr &job,
                                           const RabbitException &error)
{
    inFlight_.fetch_sub(1, std::memory_order_relaxed);
    queuedBytes_.fetch_sub(static_cast<int64_t>(job->body.size()),
                           std::memory_order_relaxed);
    if (job->exceptionCallback)
    {
        try
        {
            job->exceptionCallback(error);
        }
        catch (const std::exception &e)
        {
            LOG_ERROR << "rabbitmq publish exception callback threw: "
                      << e.what();
        }
        catch (...)
        {
            LOG_ERROR << "rabbitmq publish exception callback threw "
                         "unknown exception";
        }
    }
    else
    {
        LOG_ERROR << error.what();
    }
}

namespace
{
constexpr int64_t kReconnectInitialBackoffMs = 100;
constexpr int64_t kReconnectMaxBackoffMs = 30000;
}

void RabbitProducerImpl::markConnectionLost()
{
    if (!config_.autoReconnect)
    {
        dead_.store(true, std::memory_order_relaxed);
        queueCv_.notify_all();
        return;
    }
    conn_.reset();
    reconnecting_.store(true, std::memory_order_relaxed);
    nextRetryAt_ = std::chrono::steady_clock::now() +
                   std::chrono::milliseconds(reconnectBackoffMs_);
    reconnectBackoffMs_ =
        (std::min)(reconnectBackoffMs_ * 2, kReconnectMaxBackoffMs);
    queueCv_.notify_all();
}

bool RabbitProducerImpl::tryReconnect()
{
    try
    {
        RabbitConnection conn = openConnection(config_.connection);
        openChannel(conn.get(), kPublishChannel);
        if (config_.publisherConfirms)
        {
            checkOkResult(amqp_confirm_select(conn.get(), kPublishChannel),
                          conn.get(), "amqp_confirm_select");
        }
        conn_ = std::move(conn);
        nextSeqNo_ = 1;
        LOG_WARN << "rabbitmq producer reconnected";
        return true;
    }
    catch (const RabbitException &e)
    {
        LOG_ERROR << "rabbitmq producer reconnect attempt failed: "
                  << e.what();
        return false;
    }
    catch (const std::exception &e)
    {
        LOG_ERROR << "rabbitmq producer reconnect attempt failed: "
                  << e.what();
        return false;
    }
}

bool RabbitProducerImpl::reconnectTick()
{
    bool closeRequested = false;
    bool queueEmpty = false;
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        closeRequested = closeRequested_;
        queueEmpty = jobQueue_.empty();
    }
    if (closeRequested)
    {
        if (queueEmpty && pending_.empty())
        {
            return false;
        }
        const int64_t nowMs = std::chrono::duration_cast<
                                  std::chrono::milliseconds>(
                                  std::chrono::steady_clock::now()
                                      .time_since_epoch())
                                  .count();
        const int64_t deadline =
            shutdownDeadlineMs_.load(std::memory_order_relaxed);
        if (nowMs >= deadline)
        {
            failQueuedJobs(RabbitException(
                RabbitErrorCode::kConnection,
                "rabbitmq producer closed before the publish was written",
                true));
            failAllPending(RabbitException(
                RabbitErrorCode::kConfirmTimeout,
                "rabbitmq producer closed with a publisher-confirm "
                "outstanding (the message may already be routed; a retry "
                "can duplicate it)",
                true));
            return false;
        }
        std::unique_lock<std::mutex> lock(queueMutex_);
        queueCv_.wait_for(
            lock,
            std::chrono::milliseconds((std::max)(1, config_.ioPollTimeoutMs)));
        return true;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now < nextRetryAt_)
    {
        const auto remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                nextRetryAt_ - now);
        const auto capped =
            (std::min)(remaining,
                       std::chrono::milliseconds(
                           (std::max)(1, config_.ioPollTimeoutMs)));
        std::unique_lock<std::mutex> lock(queueMutex_);
        queueCv_.wait_for(lock, capped, [this]() {
            return closeRequested_;
        });
        return true;
    }
    if (tryReconnect())
    {
        reconnecting_.store(false, std::memory_order_relaxed);
        reconnectBackoffMs_ = kReconnectInitialBackoffMs;
        return true;
    }
    nextRetryAt_ = std::chrono::steady_clock::now() +
                   std::chrono::milliseconds(reconnectBackoffMs_);
    reconnectBackoffMs_ =
        (std::min)(reconnectBackoffMs_ * 2, kReconnectMaxBackoffMs);
    return true;
}
rabbit_internal::RabbitConnection &
RabbitProducerImpl::acquireAdminConnection()
{
    if (!adminConn_)
    {
        RabbitConnection conn = openConnection(config_.connection);
        openChannel(conn.get(), kPublishChannel);
        adminConn_ = std::move(conn);
    }
    return adminConn_;
}

RabbitQueueDeclareResponse RabbitProducerImpl::declareQueueOnAdminConnection(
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
    std::lock_guard<std::mutex> lock(adminMutex_);
    try
    {
        RabbitConnection &conn = acquireAdminConnection();
        std::vector<amqp_table_entry_t> argEntries;
        amqp_table_t args = buildTable(arguments, argEntries);
        amqp_queue_declare_ok_t *ok = amqp_queue_declare(
            conn.get(), kPublishChannel, bytesFromView(name),
            0, durable ? 1 : 0, exclusive ? 1 : 0,
            autoDelete ? 1 : 0, args);
        if (!ok)
        {
            throw makeRabbitExceptionFromReply(amqp_get_rpc_reply(conn.get()),
                                               "amqp_queue_declare");
        }
        RabbitQueueDeclareResponse result;
        result.name = bytesToString(ok->queue);
        result.messageCount = ok->message_count;
        result.consumerCount = ok->consumer_count;
        return result;
    }
    catch (...)
    {
        adminConn_.reset();
        throw;
    }
}

void RabbitProducerImpl::declareExchangeOnAdminConnection(
    const std::string &name,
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
    std::lock_guard<std::mutex> lock(adminMutex_);
    try
    {
        RabbitConnection &conn = acquireAdminConnection();
        checkOkResult(
            amqp_exchange_declare(conn.get(), kPublishChannel,
                                  bytesFromView(name), bytesFromView(type),
                                  0, durable ? 1 : 0, autoDelete ? 1 : 0,
                                  internal ? 1 : 0, emptyTable()),
            conn.get(), "amqp_exchange_declare");
    }
    catch (...)
    {
        adminConn_.reset();
        throw;
    }
}

void RabbitProducerImpl::bindQueueOnAdminConnection(
    const std::string &queue,
    const std::string &exchange,
    const std::string &routingKey)
{
    if (queue.empty() || exchange.empty())
    {
        throw RabbitException(
            RabbitErrorCode::kInvalidArgument,
            "rabbitmq bindQueue requires non-empty queue and exchange");
    }
    std::lock_guard<std::mutex> lock(adminMutex_);
    try
    {
        RabbitConnection &conn = acquireAdminConnection();
        checkOkResult(amqp_queue_bind(conn.get(), kPublishChannel,
                                      bytesFromView(queue),
                                      bytesFromView(exchange),
                                      bytesFromView(routingKey), emptyTable()),
                      conn.get(), "amqp_queue_bind");
    }
    catch (...)
    {
        adminConn_.reset();
        throw;
    }
}

RabbitQueueDeclareResponse RabbitProducerImpl::declareQueue(
    const std::string &name,
    bool durable,
    bool exclusive,
    bool autoDelete,
    const std::map<std::string, RabbitHeaderValue> &arguments)
{
    return declareQueueOnAdminConnection(name, durable, exclusive,
                                         autoDelete, arguments);
}

void RabbitProducerImpl::declareExchange(const std::string &name,
                                         RabbitExchangeType type,
                                         bool durable,
                                         bool autoDelete,
                                         bool internal)
{
    declareExchangeOnAdminConnection(name, rabbitExchangeTypeName(type),
                                     durable, autoDelete, internal);
}

void RabbitProducerImpl::declareExchange(const std::string &name,
                                         const std::string &type,
                                         bool durable,
                                         bool autoDelete,
                                         bool internal)
{
    declareExchangeOnAdminConnection(name, type, durable, autoDelete,
                                     internal);
}

void RabbitProducerImpl::bindQueue(const std::string &queue,
                                   const std::string &exchange,
                                   const std::string &routingKey)
{
    bindQueueOnAdminConnection(queue, exchange, routingKey);
}
}
}
