#include "KafkaProducerImpl.h"

#include <ultrantor/utils/Logger.h>
#include <algorithm>
#include <chrono>
#include <cstring>
#include <limits>
#include <thread>
#include <utility>

namespace drogon
{
namespace nosql
{
using namespace kafka_internal;

std::shared_ptr<KafkaProducer> KafkaProducer::newKafkaProducer(
    const KafkaProducerConfig &config)
{
    auto impl = std::make_shared<KafkaProducerImpl>(config);
    impl->startPollThread();
    return impl;
}

KafkaProducerImpl::KafkaProducerImpl(const KafkaProducerConfig &config)
    : flushTimeoutMs_(std::clamp(config.flushTimeoutMs, 0, 60000)),
      maxInFlight_(config.maxInFlight)
{
    if (config.brokers.empty())
    {
        throw KafkaException(KafkaErrorCode::kInvalidArgument,
                             "kafka producer brokers must be non-empty");
    }
    if (config.acks < -1 || config.acks > 2)
    {
        throw KafkaException(KafkaErrorCode::kInvalidArgument,
                             "kafka producer acks must be -1, 0, 1 or 2");
    }
    ConfPtr conf(rd_kafka_conf_new());
    if (!conf)
    {
        throw KafkaException(KafkaErrorCode::kInternalError,
                             "rd_kafka_conf_new failed");
    }
    setConfOption(conf.get(), "bootstrap.servers", config.brokers);
    setConfOption(conf.get(), "client.id", config.clientId);
    setConfOption(conf.get(), "acks", std::to_string(config.acks));
    setConfOption(conf.get(), "compression.type", config.compression);
    setConfOption(conf.get(), "linger.ms",
                  std::to_string(config.lingerMs));
    if (config.statisticsIntervalMs > 0)
    {
        setConfOption(conf.get(), "statistics.interval.ms",
                      std::to_string(config.statisticsIntervalMs));
    }
    for (const auto &[name, value] : config.extra)
    {
        setConfOption(conf.get(), name.c_str(), value);
    }
    rd_kafka_conf_set_events(conf.get(),
                             RD_KAFKA_EVENT_DR | RD_KAFKA_EVENT_ERROR |
                                 RD_KAFKA_EVENT_LOG |
                                 RD_KAFKA_EVENT_STATS);
    char errbuf[512];
    rk_.reset(rd_kafka_new(RD_KAFKA_PRODUCER, conf.release(), errbuf,
                           sizeof(errbuf)));
    if (!rk_)
    {
        throw KafkaException(KafkaErrorCode::kConnection,
                             std::string("failed to create kafka producer: ") +
                                 errbuf);
    }
    queue_ = rd_kafka_queue_get_main(rk_.get());
    if (!queue_)
    {
        throw KafkaException(KafkaErrorCode::kInternalError,
                             "rd_kafka_queue_get_main failed");
    }
}

void KafkaProducerImpl::startPollThread()
{
    if (pollThread_.joinable())
    {
        return;
    }
    try
    {
        auto stopFlag = stopPoll_;
        pollThread_ = std::thread(
            [weak = weak_from_this(), stopFlag]() {
                while (!stopFlag->load())
                {
                    auto self = weak.lock();
                    if (!self)
                    {
                        break;
                    }
                    bool hadEvent = self->pollOnce(100);
                    int burst = 128;
                    while (hadEvent && burst-- > 0 && !stopFlag->load())
                    {
                        self = weak.lock();
                        if (!self)
                        {
                            break;
                        }
                        hadEvent = self->pollOnce(0);
                    }
                }
            });
    }
    catch (const std::exception &e)
    {
        throw KafkaException(KafkaErrorCode::kInternalError,
                             std::string("failed to start kafka poll "
                                         "thread: ") +
                                 e.what());
    }
}

KafkaProducerImpl::~KafkaProducerImpl()
{
    closed_ = true;
    *stopPoll_ = true;
    bool onPollThread = pollThread_.joinable() &&
                        pollThread_.get_id() == std::this_thread::get_id();
    if (pollThread_.joinable())
    {
        if (onPollThread)
        {
            pollThread_.detach();
        }
        else
        {
            pollThread_.join();
        }
    }
    // Stop the dedicated flush worker. The thread handle is moved out under
    // flushMutex_ so a concurrent flushAsync() cannot start a new worker
    // while we join (flushAsync rejects once flushStopFlag_ is set). The
    // worker fails any still-queued requests with -1 before exiting, so
    // every flushAsync caller gets exactly one callback.
    {
        std::lock_guard<std::mutex> lock(flushMutex_);
        *flushStopFlag_ = true;
    }
    flushCv_.notify_all();
    std::thread flushToJoin;
    {
        std::lock_guard<std::mutex> lock(flushMutex_);
        flushToJoin = std::move(flushThread_);
    }
    if (flushToJoin.joinable())
    {
        if (flushToJoin.get_id() == std::this_thread::get_id())
        {
            // Destroyed from the flush worker itself (a flush callback
            // dropped the last reference): detach instead of joining self.
            flushToJoin.detach();
        }
        else
        {
            flushToJoin.join();
        }
    }
    if (rk_ && flushTimeoutMs_ > 0)
    {
        rd_kafka_flush(rk_.get(), flushTimeoutMs_);
    }
    while (true)
    {
        EventPtr event(rd_kafka_queue_poll(queue_, 0));
        if (!event)
        {
            break;
        }
        handleEvent(event.get());
    }
    for (auto &[name, entry] : topics_)
    {
        (void)name;
        rd_kafka_topic_destroy(entry.first);
    }
    topics_.clear();
    topicOrder_.clear();
    rk_.reset();
}

KafkaProducerImpl::TopicHandle KafkaProducerImpl::topicFor(
    const std::string &topic)
{
    while (true)
    {
        {
            std::unique_lock<std::shared_mutex> lock(topicsMutex_);
            auto it = topics_.find(topic);
            if (it != topics_.end())
            {
                topicOrder_.splice(topicOrder_.end(),
                                   topicOrder_,
                                   it->second.second);
            }
            else
            {
                while (topics_.size() >= kMaxCachedTopics &&
                       inFlight_.load(std::memory_order_relaxed) == 0 &&
                       !topicOrder_.empty())
                {
                    auto victim = topics_.find(topicOrder_.front());
                    if (victim == topics_.end())
                    {
                        topicOrder_.pop_front();
                        continue;
                    }
                    rd_kafka_topic_destroy(victim->second.first);
                    topics_.erase(victim);
                    topicOrder_.pop_front();
                }
                rd_kafka_topic_t *t =
                    rd_kafka_topic_new(rk_.get(), topic.c_str(), nullptr);
                if (!t)
                {
                    throw KafkaException(
                        KafkaErrorCode::kInternalError,
                        "rd_kafka_topic_new failed for topic: " + topic);
                }
                topicOrder_.push_back(topic);
                topics_.emplace(
                    topic,
                    std::make_pair(t, std::prev(topicOrder_.end())));
            }
        }
        std::shared_lock<std::shared_mutex> lock(topicsMutex_);
        auto it = topics_.find(topic);
        if (it != topics_.end())
        {
            return TopicHandle{it->second.first, std::move(lock)};
        }
    }
}

void KafkaProducerImpl::produce(
    const std::string &topic,
    std::string_view key,
    std::string_view value,
    const std::map<std::string, std::string> &headers,
    KafkaResultCallback &&resultCallback,
    KafkaExceptionCallback &&exceptionCallback)
{
    auto fail = [&exceptionCallback](const KafkaException &error) {
        if (exceptionCallback)
        {
            exceptionCallback(error);
        }
    };
    if (closed_)
    {
        fail(KafkaException(KafkaErrorCode::kInternalError,
                            "kafka producer is closed"));
        return;
    }
    constexpr size_t kMaxHeaders = 100;
    constexpr size_t kMaxHeaderNameBytes = 255;
    constexpr size_t kMaxMessageBytes = 16 * 1024 * 1024;
    try
    {
        validateKafkaTopicName(topic);
    }
    catch (const KafkaException &e)
    {
        fail(e);
        return;
    }
    if (headers.size() > kMaxHeaders)
    {
        fail(KafkaException(KafkaErrorCode::kInvalidArgument,
                            "too many kafka headers (max 100)"));
        return;
    }
    {
        size_t total = key.size() + value.size();
        for (const auto &[name, hdrValue] : headers)
        {
            bool badName = name.empty() || name.size() > kMaxHeaderNameBytes;
            for (char c : name)
            {
                auto u = static_cast<unsigned char>(c);
                if (u < 0x20 || u == 0x7F)
                {
                    badName = true;
                    break;
                }
            }
            if (badName)
            {
                fail(KafkaException(KafkaErrorCode::kInvalidArgument,
                                    "invalid kafka header name"));
                return;
            }
            total += name.size() + hdrValue.size();
            if (total > kMaxMessageBytes)
            {
                fail(KafkaException(
                    KafkaErrorCode::kInvalidArgument,
                    "kafka message exceeds the 16 MiB drogon-side cap"));
                return;
            }
        }
    }
    struct InFlightGuard
    {
        std::atomic<int64_t> *counter{nullptr};
        bool active{false};
        ~InFlightGuard()
        {
            if (active && counter)
            {
                counter->fetch_sub(1);
            }
        }
        void dismiss()
        {
            active = false;
        }
    };
    InFlightGuard inFlightGuard{&inFlight_, false};
    if (maxInFlight_ > 0)
    {
        if (inFlight_.fetch_add(1) >= static_cast<int64_t>(maxInFlight_))
        {
            inFlight_.fetch_sub(1);
            fail(KafkaException(KafkaErrorCode::kQueueFull,
                                "kafka producer maxInFlight reached",
                                true));
            return;
        }
        inFlightGuard.active = true;
    }
    std::unique_ptr<Pending> pending(new Pending{
        std::move(resultCallback), std::move(exceptionCallback)});
    auto failPending = [&pending](const KafkaException &error) {
        if (pending->exceptionCallback)
        {
            pending->exceptionCallback(error);
        }
    };
    HeadersPtr hdrs;
    if (!headers.empty())
    {
        hdrs.reset(rd_kafka_headers_new(headers.size()));
        if (!hdrs)
        {
            failPending(KafkaException(KafkaErrorCode::kInternalError,
                                       "rd_kafka_headers_new failed"));
            return;
        }
        for (const auto &[name, hdrValue] : headers)
        {
            auto herr = rd_kafka_header_add(hdrs.get(), name.c_str(), -1,
                                            hdrValue.data(),
                                            hdrValue.size());
            if (herr != RD_KAFKA_RESP_ERR_NO_ERROR)
            {
                failPending(makeKafkaException(herr, "rd_kafka_header_add",
                                        KafkaErrorCode::kInternalError));
                return;
            }
        }
    }
    TopicHandle topicHandle;
    try
    {
        topicHandle = topicFor(topic);
    }
    catch (const KafkaException &e)
    {
        failPending(e);
        return;
    }
    rd_kafka_topic_t *rkt = topicHandle.topic;
    const char *keyData = key.empty() ? "" : key.data();
    const char *valueData = value.empty() ? "" : value.data();
    rd_kafka_resp_err_t err;
    if (hdrs)
    {
        err = rd_kafka_producev(rk_.get(),
                                RD_KAFKA_V_RKT(rkt),
                                RD_KAFKA_V_KEY(const_cast<char *>(keyData), key.size()),
                                RD_KAFKA_V_VALUE(const_cast<char *>(valueData), value.size()),
                                RD_KAFKA_V_MSGFLAGS(RD_KAFKA_MSG_F_COPY),
                                RD_KAFKA_V_HEADERS(hdrs.get()),
                                RD_KAFKA_V_PARTITION(RD_KAFKA_PARTITION_UA),
                                RD_KAFKA_V_OPAQUE(pending.get()),
                                RD_KAFKA_V_END);
    }
    else
    {
        err = rd_kafka_producev(rk_.get(),
                                RD_KAFKA_V_RKT(rkt),
                                RD_KAFKA_V_KEY(const_cast<char *>(keyData), key.size()),
                                RD_KAFKA_V_VALUE(const_cast<char *>(valueData), value.size()),
                                RD_KAFKA_V_MSGFLAGS(RD_KAFKA_MSG_F_COPY),
                                RD_KAFKA_V_PARTITION(RD_KAFKA_PARTITION_UA),
                                RD_KAFKA_V_OPAQUE(pending.get()),
                                RD_KAFKA_V_END);
    }
    if (err != RD_KAFKA_RESP_ERR_NO_ERROR)
    {
        failPending(makeKafkaException(err, "produce"));
        return;
    }
    inFlightGuard.dismiss();
    (void)pending.release();
    (void)hdrs.release();
}

int KafkaProducerImpl::flush(int timeoutMs)
{
    if (!rk_ || timeoutMs < 0)
    {
        return rk_ ? rd_kafka_flush(rk_.get(), 0) : 0;
    }
    return rd_kafka_flush(rk_.get(), timeoutMs);
}

void KafkaProducer::flushAsync(KafkaFlushCallback callback)
{
    // KafkaProducer itself does not derive from enable_shared_from_this, so
    // the default implementation has no safe way to keep `this` alive past
    // the call. KafkaProducerImpl (the factory-created subclass) provides
    // the real dedicated-worker implementation; delegate to it when the
    // dynamic type is the impl. For any other subclass the honest result is
    // -1 ("flush could not be queued"), never a raw-this capture that could
    // outlive the producer.
    auto *impl = dynamic_cast<KafkaProducerImpl *>(this);
    if (!impl)
    {
        if (callback)
        {
            callback(-1);
        }
        return;
    }
    impl->flushAsync(std::move(callback));
}

void KafkaProducerImpl::ensureFlushWorker()
{
    // Called with flushMutex_ held. Lazily starts the single dedicated
    // flush worker. The shared bounded executor is deliberately NOT used
    // here: a flush blocks for up to flushTimeoutMs, and occupying a shared
    // worker that long starved every other NoSQL client (Mongo/ES/Meili/
    // Milvus/Qdrant/ClickHouse) into kOverloaded.
    if (flushThreadStarted_)
    {
        return;
    }
    try
    {
        flushThread_ = std::thread([this]() { flushWorkerLoop(); });
        flushThreadStarted_ = true;
    }
    catch (const std::exception &e)
    {
        throw KafkaException(KafkaErrorCode::kInternalError,
                             std::string("failed to start kafka flush "
                                         "worker: ") +
                                 e.what());
    }
}

void KafkaProducerImpl::flushAsync(KafkaFlushCallback callback)
{
    if (!rk_)
    {
        if (callback)
        {
            callback(0);
        }
        return;
    }
    {
        std::lock_guard<std::mutex> lock(flushMutex_);
        if (flushStopFlag_->load(std::memory_order_acquire) || closed_)
        {
            // Shutting down: report the documented "could not be queued"
            // result (-1) instead of touching a dying object.
            if (callback)
            {
                callback(-1);
            }
            return;
        }
        try
        {
            ensureFlushWorker();
        }
        catch (const KafkaException &)
        {
            if (callback)
            {
                callback(-1);
            }
            return;
        }
        flushQueue_.push_back(FlushRequest{
            std::chrono::steady_clock::now() +
                std::chrono::milliseconds(flushTimeoutMs_),
            std::move(callback)});
    }
    flushCv_.notify_one();
}

void KafkaProducerImpl::flushWorkerLoop()
{
    const auto stopFlag = flushStopFlag_;
    while (!stopFlag->load(std::memory_order_acquire))
    {
        FlushRequest request;
        {
            std::unique_lock<std::mutex> lock(flushMutex_);
            flushCv_.wait(lock, [this, &stopFlag]() {
                return stopFlag->load(std::memory_order_acquire) ||
                       !flushQueue_.empty();
            });
            if (stopFlag->load(std::memory_order_acquire))
            {
                break;
            }
            request = std::move(flushQueue_.front());
            flushQueue_.pop_front();
        }
        // Bounded wait in small slices: rd_kafka_flush(0) is a cheap
        // outqheight poll and the 10ms slice keeps the worker responsive to
        // shutdown/close while a flush is outstanding. This wait runs on
        // the producer's OWN worker, never on a shared executor thread.
        int remaining = -1;
        while (true)
        {
            remaining = rk_ ? rd_kafka_flush(rk_.get(), 0) : 0;
            if (remaining == 0 ||
                stopFlag->load(std::memory_order_relaxed) ||
                closed_.load(std::memory_order_relaxed))
            {
                break;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now >= request.deadline)
            {
                break;
            }
            const auto slice = std::chrono::duration_cast<
                std::chrono::milliseconds>(request.deadline - now);
            std::this_thread::sleep_for(
                (std::min)(std::chrono::milliseconds(10), slice));
        }
        if (request.callback)
        {
            try
            {
                request.callback(remaining);
            }
            catch (const std::exception &e)
            {
                LOG_ERROR << "kafka flush callback threw: " << e.what();
            }
            catch (...)
            {
                LOG_ERROR << "kafka flush callback threw unknown exception";
            }
        }
    }
    // Shutdown: fail any still-queued requests so every flushAsync caller
    // gets exactly one callback (matching the previous executor-based
    // behavior, where a queued flush reported -1 once the producer was
    // gone).
    while (true)
    {
        FlushRequest request;
        {
            std::lock_guard<std::mutex> lock(flushMutex_);
            if (flushQueue_.empty())
            {
                break;
            }
            request = std::move(flushQueue_.front());
            flushQueue_.pop_front();
        }
        if (request.callback)
        {
            try
            {
                request.callback(-1);
            }
            catch (const std::exception &e)
            {
                LOG_ERROR << "kafka flush callback threw: " << e.what();
            }
            catch (...)
            {
                LOG_ERROR << "kafka flush callback threw unknown exception";
            }
        }
    }
}

void KafkaProducerImpl::setStatsCallback(KafkaStatsCallback callback)
{
    std::lock_guard<std::mutex> lock(statsMutex_);
    statsCallback_ = std::move(callback);
}

bool KafkaProducerImpl::pollOnce(int timeoutMs)
{
    EventPtr event(rd_kafka_queue_poll(queue_, timeoutMs));
    if (!event)
    {
        return false;
    }
    handleEvent(event.get());
    return true;
}

void KafkaProducerImpl::handleEvent(rd_kafka_event_t *event)
{
    switch (rd_kafka_event_type(event))
    {
        case RD_KAFKA_EVENT_DR:
        {
            while (const auto *message =
                       rd_kafka_event_message_next(event))
            {
                handleDelivery(message);
            }
            break;
        }
        case RD_KAFKA_EVENT_ERROR:
        {
            auto err = rd_kafka_event_error(event);
            const char *reason = rd_kafka_event_error_string(event);
            bool fatal = rd_kafka_event_error_is_fatal(event);
            auto exception = makeKafkaException(err, "kafka producer");
            if (fatal)
            {
                LOG_FATAL << exception.what() << " (" << (reason ? reason : "")
                          << ")";
            }
            else
            {
                LOG_ERROR << exception.what() << " (" << (reason ? reason : "")
                          << ")";
            }
            break;
        }
        case RD_KAFKA_EVENT_STATS:
        {
            const char *json = rd_kafka_event_stats(event);
            if (!json)
            {
                break;
            }
            constexpr size_t kMaxStatsBytes = 4 * 1024 * 1024;
            if (std::strlen(json) > kMaxStatsBytes)
            {
                LOG_WARN << "kafka stats payload exceeds 4 MiB cap, "
                            "skipping stats callback";
                break;
            }
            KafkaStatsCallback callback;
            {
                std::lock_guard<std::mutex> lock(statsMutex_);
                callback = statsCallback_;
            }
            if (callback)
            {
                try
                {
                    callback(std::string(json));
                }
                catch (const std::exception &e)
                {
                    LOG_ERROR << "kafka stats callback threw: " << e.what();
                }
                catch (...)
                {
                    LOG_ERROR << "kafka stats callback threw unknown "
                                 "exception";
                }
            }
            break;
        }
        case RD_KAFKA_EVENT_LOG:
        {
            const char *facility = nullptr;
            const char *message = nullptr;
            int level = 0;
            rd_kafka_event_log(event, &facility, &message, &level);
            LOG_DEBUG << "kafka [" << (facility ? facility : "") << "] "
                      << (message ? message : "");
            break;
        }
        default:
            break;
    }
}

void KafkaProducerImpl::handleDelivery(const rd_kafka_message_t *message)
{
    auto *raw = static_cast<Pending *>(message->_private);
    if (!raw)
    {
        return;
    }
    std::unique_ptr<Pending> pending(raw);
    if (maxInFlight_ > 0)
    {
        inFlight_.fetch_sub(1);
    }
    if (message->err == RD_KAFKA_RESP_ERR_NO_ERROR)
    {
        if (!pending->resultCallback)
        {
            return;
        }
        KafkaProduceResult result;
        result.topic = message->rkt ? rd_kafka_topic_name(message->rkt) : "";
        result.partition = message->partition;
        result.offset = message->offset;
        try
        {
            pending->resultCallback(result);
        }
        catch (const std::exception &e)
        {
            LOG_ERROR << "kafka delivery callback threw: " << e.what();
        }
        catch (...)
        {
            LOG_ERROR << "kafka delivery callback threw unknown exception";
        }
    }
    else
    {
        if (pending->exceptionCallback)
        {
            try
            {
                pending->exceptionCallback(
                    makeKafkaException(message->err, "produce delivery"));
            }
            catch (const std::exception &e)
            {
                LOG_ERROR << "kafka delivery exception callback threw: "
                          << e.what();
            }
            catch (...)
            {
                LOG_ERROR << "kafka delivery exception callback threw "
                             "unknown exception";
            }
        }
        else
        {
            LOG_ERROR << makeKafkaException(message->err,
                                            "produce delivery")
                             .what();
        }
    }
}
}
}
