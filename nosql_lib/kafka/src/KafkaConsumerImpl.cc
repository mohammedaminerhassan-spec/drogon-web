#include "KafkaConsumerImpl.h"

#include <ultrantor/utils/Logger.h>
#include <algorithm>
#include <utility>
#include <vector>

namespace drogon
{
namespace nosql
{
using namespace kafka_internal;
void kafkaRebalanceTrampoline(
    rd_kafka_t *rk,
    rd_kafka_resp_err_t err,
    rd_kafka_topic_partition_list_t *partitions,
    void *opaque)
{
    auto *self = static_cast<KafkaConsumerImpl *>(opaque);
    if (!self)
    {
        return;
    }
    if (err == RD_KAFKA_RESP_ERR__ASSIGN_PARTITIONS)
    {
        rd_kafka_assign(rk, partitions);
        self->handleRebalance(KafkaRebalanceEvent::kAssigned, partitions);
    }
    else if (err == RD_KAFKA_RESP_ERR__REVOKE_PARTITIONS)
    {
        rd_kafka_assign(rk, nullptr);
        self->handleRebalance(KafkaRebalanceEvent::kRevoked, partitions);
    }
    else
    {
        LOG_ERROR << "kafka rebalance error: " << rd_kafka_err2str(err);
        self->handleRebalance(KafkaRebalanceEvent::kLost, partitions);
    }
}

void kafkaOffsetCommitTrampoline(
    rd_kafka_t *,
    rd_kafka_resp_err_t err,
    rd_kafka_topic_partition_list_t *,
    void *)
{
    if (err != RD_KAFKA_RESP_ERR_NO_ERROR)
    {
        LOG_ERROR << "kafka async offset commit failed: "
                  << rd_kafka_err2str(err);
    }
}

std::shared_ptr<KafkaConsumer> KafkaConsumer::newKafkaConsumer(
    const KafkaConsumerConfig &config,
    ultrantor::EventLoop *loop)
{
    return std::make_shared<KafkaConsumerImpl>(config, loop);
}

KafkaConsumerImpl::KafkaConsumerImpl(const KafkaConsumerConfig &config,
                                     ultrantor::EventLoop *loop)
    : loop_(loop),
      pollTimeoutMs_(std::clamp(config.pollTimeoutMs, 1, 1000))
{
    if (config.brokers.empty())
    {
        throw KafkaException(KafkaErrorCode::kInvalidArgument,
                             "kafka consumer brokers must be non-empty");
    }
    if (config.groupId.empty())
    {
        throw KafkaException(KafkaErrorCode::kInvalidArgument,
                             "kafka consumer groupId must be non-empty");
    }
    ConfPtr conf(rd_kafka_conf_new());
    if (!conf)
    {
        throw KafkaException(KafkaErrorCode::kInternalError,
                             "rd_kafka_conf_new failed");
    }
    setConfOption(conf.get(), "bootstrap.servers", config.brokers);
    setConfOption(conf.get(), "client.id", config.clientId);
    setConfOption(conf.get(), "group.id", config.groupId);
    setConfOption(conf.get(), "enable.auto.commit",
                  config.autoCommit ? "true" : "false");
    setConfOption(conf.get(), "auto.offset.reset",
                  config.autoOffsetReset);
    setConfOption(conf.get(), "enable.partition.eof",
                  config.enablePartitionEof ? "true" : "false");
    for (const auto &[name, value] : config.extra)
    {
        setConfOption(conf.get(), name.c_str(), value);
    }
    rd_kafka_conf_set_opaque(conf.get(), this);
    rd_kafka_conf_set_rebalance_cb(conf.get(), &kafkaRebalanceTrampoline);
    rd_kafka_conf_set_offset_commit_cb(conf.get(),
                                       &kafkaOffsetCommitTrampoline);
    char errbuf[512];
    rk_.reset(rd_kafka_new(RD_KAFKA_CONSUMER, conf.release(), errbuf,
                           sizeof(errbuf)));
    if (!rk_)
    {
        throw KafkaException(KafkaErrorCode::kConnection,
                             std::string("failed to create kafka "
                                         "consumer: ") +
                                 errbuf);
    }
}

KafkaConsumerImpl::~KafkaConsumerImpl()
{
    stop();
    closeConsumer();
    rk_.reset();
}

void KafkaConsumerImpl::subscribe(const std::vector<std::string> &topics)
{
    if (topics.empty())
    {
        throw KafkaException(KafkaErrorCode::kInvalidArgument,
                             "subscribe requires at least one topic");
    }
    for (const auto &topic : topics)
    {
        validateKafkaTopicName(topic);
    }
    TopicPartitionListPtr list(
        rd_kafka_topic_partition_list_new(topics.size()));
    if (!list)
    {
        throw KafkaException(KafkaErrorCode::kInternalError,
                             "rd_kafka_topic_partition_list_new failed");
    }
    for (const auto &topic : topics)
    {
        rd_kafka_topic_partition_list_add(list.get(), topic.c_str(),
                                          RD_KAFKA_PARTITION_UA);
    }
    auto err = rd_kafka_subscribe(rk_.get(), list.get());
    if (err != RD_KAFKA_RESP_ERR_NO_ERROR)
    {
        throw makeKafkaException(err, "subscribe",
                                 KafkaErrorCode::kConsumerError);
    }
}

void KafkaConsumerImpl::start(KafkaMessageCallback &&callback)
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopped_)
        {
            throw KafkaException(
                KafkaErrorCode::kInternalError,
                "kafka consumer is stopped (terminal); create a new "
                "KafkaConsumer to consume again");
        }
        if (started_)
        {
            throw KafkaException(KafkaErrorCode::kInternalError,
                                 "kafka consumer already started");
        }
        messageCallback_ = std::move(callback);
        started_ = true;
    }
    *stopFlag_ = false;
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
                    bool hadMessage = self->pollOnce(self->pollTimeoutMs_);
                    int burst = 128;
                    while (hadMessage && burst-- > 0 && !stopFlag->load())
                    {
                        self = weak.lock();
                        if (!self)
                        {
                            break;
                        }
                        hadMessage = self->pollOnce(0);
                    }
                    if (self)
                    {
                        self->flushLoopBatch();
                    }
                }
            });
    }
    catch (const std::exception &e)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        started_ = false;
        messageCallback_ = nullptr;
        throw KafkaException(KafkaErrorCode::kInternalError,
                             std::string("failed to start kafka poll "
                                         "thread: ") +
                                 e.what());
    }
}

void KafkaConsumerImpl::stop()
{
    bool onPollThread = pollThread_.joinable() &&
                        pollThread_.get_id() == std::this_thread::get_id();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopped_ = true;
    }
    *stopFlag_ = true;
    if (pollThread_.joinable())
    {
        if (onPollThread)
        {
            pollThread_.detach();
            return;
        }
        pollThread_.join();
    }
    closeConsumer();
}

void KafkaConsumerImpl::closeConsumer()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (consumerClosed_ || !rk_)
        {
            return;
        }
        consumerClosed_ = true;
    }
    auto err = rd_kafka_consumer_close(rk_.get());
    if (err != RD_KAFKA_RESP_ERR_NO_ERROR)
    {
        LOG_ERROR << "kafka consumer close failed: "
                  << rd_kafka_err2str(err);
    }
}

void KafkaConsumerImpl::reportError(const KafkaException &error)
{
    KafkaExceptionCallback callback;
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
            LOG_ERROR << "kafka error callback threw: " << e.what();
        }
        catch (...)
        {
            LOG_ERROR << "kafka error callback threw unknown exception";
        }
    }
}

void KafkaConsumerImpl::handleRebalance(
    KafkaRebalanceEvent event,
    const rd_kafka_topic_partition_list_t *partitions)
{
    std::vector<KafkaTopicPartition> tps;
    if (partitions)
    {
        tps.reserve(static_cast<size_t>(partitions->cnt));
        for (int i = 0; i < partitions->cnt; ++i)
        {
            const auto &tp = partitions->elems[i];
            if (tp.partition < 0 || !tp.topic)
            {
                continue;
            }
            tps.push_back(KafkaTopicPartition{tp.topic, tp.partition});
        }
    }
    {
        // Bump the assignment epoch under mutex_ together with the
        // watermark erase so loop-delivered batches tagged with an older
        // epoch skip watermark recording atomically with the erase: a
        // recordHandled() racing an erase would re-insert a watermark for
        // a revoked partition (stale commits / NOT_OWNER later). Bumping
        // on every event (including kAssigned) also fences batches that
        // were polled under a previous assignment cycle.
        std::lock_guard<std::mutex> lock(mutex_);
        assignmentEpoch_.fetch_add(1, std::memory_order_relaxed);
        if (event != KafkaRebalanceEvent::kAssigned)
        {
            for (const auto &tp : tps)
            {
                offsets_.eraseTopicPartition(tp.topic, tp.partition);
            }
        }
    }
    {
        std::lock_guard<std::mutex> lock(assignedMutex_);
        if (event == KafkaRebalanceEvent::kAssigned)
        {
            assignedPartitions_ = tps;
        }
        else
        {
            auto &cache = assignedPartitions_;
            cache.erase(std::remove_if(cache.begin(),
                                       cache.end(),
                                       [&tps](const KafkaTopicPartition &tp) {
                                           for (const auto &revoked : tps)
                                           {
                                               if (revoked.topic == tp.topic &&
                                                   revoked.partition ==
                                                       tp.partition)
                                               {
                                                   return true;
                                               }
                                           }
                                           return false;
                                       }),
                        cache.end());
            if (cache.empty())
            {
                backpressurePaused_.store(false,
                                          std::memory_order_relaxed);
            }
        }
    }
    KafkaRebalanceCallback callback;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        callback = rebalanceCallback_;
    }
    if (!callback)
    {
        return;
    }
    try
    {
        callback(event, tps);
    }
    catch (const std::exception &e)
    {
        LOG_ERROR << "kafka rebalance callback threw: " << e.what();
    }
    catch (...)
    {
        LOG_ERROR << "kafka rebalance callback threw unknown exception";
    }
}

bool KafkaConsumerImpl::pollOnce(int timeoutMs)
{
    rd_kafka_message_t *message =
        rd_kafka_consumer_poll(rk_.get(), timeoutMs);
    if (!message)
    {
        return false;
    }
    if (message->err == RD_KAFKA_RESP_ERR__PARTITION_EOF)
    {
        rd_kafka_message_destroy(message);
        return true;
    }
    if (message->err != RD_KAFKA_RESP_ERR_NO_ERROR)
    {
        auto error = makeKafkaException(message->err, "consume poll",
                                        KafkaErrorCode::kConsumerError);
        LOG_ERROR << error.what();
        rd_kafka_message_destroy(message);
        reportError(error);
        return true;
    }

    KafkaMessage out;
    out.topic = message->rkt ? rd_kafka_topic_name(message->rkt) : "";
    out.partition = message->partition;
    out.offset = message->offset;
    if (message->key)
    {
        out.key.assign(static_cast<const char *>(message->key),
                       static_cast<size_t>(message->key_len));
    }
    if (message->payload)
    {
        out.value.assign(static_cast<const char *>(message->payload),
                         static_cast<size_t>(message->len));
    }
    rd_kafka_timestamp_type_t tsType = RD_KAFKA_TIMESTAMP_NOT_AVAILABLE;
    out.timestampMs = rd_kafka_message_timestamp(message, &tsType);
    out.timestampType = static_cast<KafkaTimestampType>(static_cast<int>(tsType));
    rd_kafka_headers_t *headers = nullptr;
    auto herr = rd_kafka_message_headers(message, &headers);
    if (herr == RD_KAFKA_RESP_ERR_NO_ERROR && headers)
    {
        constexpr size_t kMaxWireHeaders = 1000;
        size_t cnt = rd_kafka_header_cnt(headers);
        if (cnt > kMaxWireHeaders)
        {
            LOG_WARN << "kafka message has " << cnt
                     << " headers, truncating to " << kMaxWireHeaders;
            cnt = kMaxWireHeaders;
        }
        out.headers.reserve(cnt);
        for (size_t i = 0; i < cnt; ++i)
        {
            const char *name = nullptr;
            const void *value = nullptr;
            size_t valueSize = 0;
            auto gerr = rd_kafka_header_get_all(headers, i, &name, &value,
                                                &valueSize);
            if (gerr != RD_KAFKA_RESP_ERR_NO_ERROR || !name)
            {
                continue;
            }
            std::string val;
            if (value && valueSize > 0)
            {
                val.assign(static_cast<const char *>(value), valueSize);
            }
            out.headers.emplace_back(name, std::move(val));
        }
    }
    else if (herr != RD_KAFKA_RESP_ERR_NO_ERROR &&
             herr != RD_KAFKA_RESP_ERR__NOENT)
    {
        LOG_WARN << "kafka message headers unavailable: "
                 << rd_kafka_err2str(herr);
    }

    KafkaMessageCallback callback;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        callback = messageCallback_;
    }
    bool delivered = callback != nullptr;
    if (callback && loop_)
    {
        // Accumulate into the poll-thread batch; flushLoopBatch submits
        // one loop task per burst. The message carries its own
        // topic/partition/offset for watermark recording on the loop, plus
        // the assignment epoch it was polled under (see EpochTaggedMessage:
        // a rebalance between polling and delivery fences the watermark
        // recording for revoked partitions).
        bool flushNow = false;
        {
            std::lock_guard<std::mutex> lock(loopBatchMutex_);
            loopBatch_.push_back(EpochTaggedMessage{
                assignmentEpoch_.load(std::memory_order_relaxed),
                std::move(out)});
            flushNow = loopBatch_.size() >= kLoopBatchSize;
        }
        if (flushNow)
        {
            flushLoopBatch();
        }
    }
    else if (callback)
    {
        try
        {
            callback(out);
        }
        catch (const std::exception &e)
        {
            delivered = false;
            LOG_ERROR << "kafka message callback threw: " << e.what();
        }
        catch (...)
        {
            delivered = false;
            LOG_ERROR << "kafka message callback threw unknown exception";
        }
        if (delivered)
        {
            std::lock_guard<std::mutex> lock(mutex_);
            offsets_.recordHandled(out.topic,
                                   message->partition,
                                   message->offset);
        }
    }
    rd_kafka_message_destroy(message);
    return true;
}

kafka_internal::TopicPartitionListPtr
KafkaConsumerImpl::buildPartitionList(
    const std::vector<KafkaTopicPartition> &partitions)
{
    if (partitions.empty())
    {
        return nullptr;
    }
    kafka_internal::TopicPartitionListPtr list(
        rd_kafka_topic_partition_list_new(partitions.size()));
    if (!list)
    {
        return nullptr;
    }
    for (const auto &tp : partitions)
    {
        rd_kafka_topic_partition_list_add(list.get(),
                                          tp.topic.c_str(),
                                          tp.partition);
    }
    return list;
}

void KafkaConsumerImpl::applyAssignmentPause(bool pause)
{
    if (!rk_)
    {
        return;
    }
    std::vector<KafkaTopicPartition> partitions;
    {
        std::lock_guard<std::mutex> lock(assignedMutex_);
        partitions = assignedPartitions_;
    }
    auto list = buildPartitionList(partitions);
    if (!list)
    {
        return;
    }
    const auto err = pause ? rd_kafka_pause_partitions(rk_.get(), list.get())
                           : rd_kafka_resume_partitions(rk_.get(), list.get());
    if (err != RD_KAFKA_RESP_ERR_NO_ERROR)
    {
        LOG_ERROR << "kafka consumer "
                  << (pause ? "pause" : "resume")
                  << " of assigned partitions failed: "
                  << rd_kafka_err2str(err);
    }
}

void KafkaConsumerImpl::pauseAssignedIfBacklogged()
{
    if (queuedUndelivered_.load(std::memory_order_relaxed) <=
            kBackpressureHighWatermark ||
        backpressurePaused_.exchange(true, std::memory_order_relaxed))
    {
        return;
    }
    LOG_WARN << "kafka consumer loop backlog exceeds "
             << kBackpressureHighWatermark
             << " undelivered messages; pausing assigned partitions";
    applyAssignmentPause(true);
}

void KafkaConsumerImpl::maybeResumeAssignedAfterBatch(size_t batchSize)
{
    const size_t queued =
        queuedUndelivered_.fetch_sub(batchSize, std::memory_order_relaxed) -
        batchSize;
    if (queued < kBackpressureLowWatermark &&
        backpressurePaused_.exchange(false, std::memory_order_relaxed))
    {
        LOG_WARN << "kafka consumer loop backlog drained to " << queued
                 << "; resuming assigned partitions";
        applyAssignmentPause(false);
    }
}

void KafkaConsumerImpl::flushLoopBatch()
{
    if (!loop_)
    {
        return;
    }
    std::vector<EpochTaggedMessage> batch;
    {
        std::lock_guard<std::mutex> lock(loopBatchMutex_);
        if (loopBatch_.empty())
        {
            return;
        }
        batch.swap(loopBatch_);
    }
    const size_t batchSize = batch.size();
    KafkaMessageCallback callback;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        callback = messageCallback_;
    }
    if (!callback)
    {
        return;
    }
    queuedUndelivered_.fetch_add(batchSize, std::memory_order_relaxed);
    std::weak_ptr<KafkaConsumerImpl> weakSelf = weak_from_this();
    loop_->queueInLoop([weakSelf,
                        callback = std::move(callback),
                        batch = std::move(batch),
                        batchSize]() mutable {
        for (auto &entry : batch)
        {
            const KafkaMessage &msg = entry.message;
            bool handled = false;
            try
            {
                callback(msg);
                handled = true;
            }
            catch (const std::exception &e)
            {
                LOG_ERROR << "kafka message callback threw: " << e.what();
            }
            catch (...)
            {
                LOG_ERROR << "kafka message callback threw unknown "
                             "exception";
            }
            if (handled)
            {
                if (auto self = weakSelf.lock())
                {
                    // Fence watermark recording on the assignment epoch:
                    // if a rebalance happened between polling this message
                    // and delivering it, the partition may have been
                    // revoked, and recording would re-insert a watermark
                    // for a partition we no longer own (stale commits /
                    // NOT_OWNER on a later commit()). The epoch is read
                    // under mutex_ so the check is atomic with the erase
                    // handleRebalance() performs. Delivery still happens
                    // regardless (at-least-once); only the watermark is
                    // skipped, which errs toward redelivery.
                    std::lock_guard<std::mutex> lock(self->mutex_);
                    if (entry.epoch ==
                        self->assignmentEpoch_.load(
                            std::memory_order_relaxed))
                    {
                        self->offsets_.recordHandled(msg.topic,
                                                     msg.partition,
                                                     msg.offset);
                    }
                }
            }
        }
        if (auto self = weakSelf.lock())
        {
            self->maybeResumeAssignedAfterBatch(batchSize);
        }
    });
    pauseAssignedIfBacklogged();
}

kafka_internal::TopicPartitionListPtr
KafkaConsumerImpl::buildStoredOffsetList()
{
    std::lock_guard<std::mutex> lock(mutex_);
    const auto &committed = offsets_.committed();
    if (committed.empty())
    {
        return nullptr;
    }
    size_t totalPartitions = 0;
    for (const auto &[topic, partitions] : committed)
    {
        (void)topic;
        totalPartitions += partitions.size();
    }
    TopicPartitionListPtr list(
        rd_kafka_topic_partition_list_new(totalPartitions));
    if (!list)
    {
        throw KafkaException(KafkaErrorCode::kInternalError,
                             "rd_kafka_topic_partition_list_new failed");
    }
    for (const auto &[topic, partitions] : committed)
    {
        for (const auto &[partition, nextOffset] : partitions)
        {
            auto *tp = rd_kafka_topic_partition_list_add(
                list.get(), topic.c_str(), partition);
            tp->offset = nextOffset;
        }
    }
    return list;
}

void KafkaConsumerImpl::commit()
{
    auto list = buildStoredOffsetList();
    if (!list)
    {
        return;
    }
    auto err = rd_kafka_commit(rk_.get(), list.get(), 0);
    if (err != RD_KAFKA_RESP_ERR_NO_ERROR)
    {
        throw makeKafkaException(err, "commit",
                                 KafkaErrorCode::kConsumerError);
    }
}

void KafkaConsumerImpl::commit(const KafkaMessage &message)
{
    validateKafkaTopicName(message.topic);
    if (message.partition < 0)
    {
        throw KafkaException(KafkaErrorCode::kInvalidArgument,
                             "commit(message) requires partition >= 0");
    }
    TopicPartitionListPtr list(rd_kafka_topic_partition_list_new(1));
    if (!list)
    {
        throw KafkaException(KafkaErrorCode::kInternalError,
                             "rd_kafka_topic_partition_list_new failed");
    }
    auto *tp = rd_kafka_topic_partition_list_add(
        list.get(), message.topic.c_str(), message.partition);
    tp->offset = message.offset + 1;
    auto err = rd_kafka_commit(rk_.get(), list.get(), 0);
    if (err != RD_KAFKA_RESP_ERR_NO_ERROR)
    {
        throw makeKafkaException(err, "commit(message)",
                                 KafkaErrorCode::kConsumerError);
    }
}

void KafkaConsumerImpl::asyncCommit()
{
    TopicPartitionListPtr list;
    try
    {
        list = buildStoredOffsetList();
    }
    catch (const KafkaException &e)
    {
        reportError(e);
        return;
    }
    if (!list)
    {
        return;
    }
    auto err = rd_kafka_commit(rk_.get(), list.get(), 1);
    if (err != RD_KAFKA_RESP_ERR_NO_ERROR)
    {
        reportError(makeKafkaException(err, "async commit",
                                       KafkaErrorCode::kConsumerError));
    }
}

void KafkaConsumerImpl::seek(const std::string &topic,
                             int32_t partition,
                             int64_t offset,
                             int timeoutMs)
{
    validateKafkaTopicName(topic);
    if (partition < 0)
    {
        throw KafkaException(KafkaErrorCode::kInvalidArgument,
                             "seek requires partition >= 0");
    }
    if (offset < 0)
    {
        throw KafkaException(KafkaErrorCode::kInvalidArgument,
                             "seek offset must be >= 0");
    }
    TopicPartitionListPtr list(rd_kafka_topic_partition_list_new(1));
    if (!list)
    {
        throw KafkaException(KafkaErrorCode::kSeekError,
                             "rd_kafka_topic_partition_list_new failed");
    }
    auto *tp = rd_kafka_topic_partition_list_add(list.get(),
                                                 topic.c_str(), partition);
    tp->offset = offset;
    if (auto *errObj =
            rd_kafka_seek_partitions(rk_.get(), list.get(), timeoutMs))
    {
        throw makeKafkaException(errObj, "seek", KafkaErrorCode::kSeekError);
    }
    if (list->cnt == 1 && list->elems[0].err != RD_KAFKA_RESP_ERR_NO_ERROR)
    {
        throw makeKafkaException(list->elems[0].err, "seek",
                                 KafkaErrorCode::kSeekError);
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        offsets_.eraseTopicPartition(topic, partition);
    }
}

void KafkaConsumerImpl::pause(const std::string &topic, int32_t partition)
{
    validateKafkaTopicName(topic);
    if (partition < 0)
    {
        throw KafkaException(KafkaErrorCode::kInvalidArgument,
                             "pause requires partition >= 0");
    }
    TopicPartitionListPtr list(rd_kafka_topic_partition_list_new(1));
    if (!list)
    {
        throw KafkaException(KafkaErrorCode::kConsumerError,
                             "rd_kafka_topic_partition_list_new failed");
    }
    rd_kafka_topic_partition_list_add(list.get(), topic.c_str(), partition);
    auto err = rd_kafka_pause_partitions(rk_.get(), list.get());
    if (err != RD_KAFKA_RESP_ERR_NO_ERROR)
    {
        throw makeKafkaException(err, "pause",
                                 KafkaErrorCode::kConsumerError);
    }
}

void KafkaConsumerImpl::resume(const std::string &topic, int32_t partition)
{
    validateKafkaTopicName(topic);
    if (partition < 0)
    {
        throw KafkaException(KafkaErrorCode::kInvalidArgument,
                             "resume requires partition >= 0");
    }
    TopicPartitionListPtr list(rd_kafka_topic_partition_list_new(1));
    if (!list)
    {
        throw KafkaException(KafkaErrorCode::kConsumerError,
                             "rd_kafka_topic_partition_list_new failed");
    }
    rd_kafka_topic_partition_list_add(list.get(), topic.c_str(), partition);
    auto err = rd_kafka_resume_partitions(rk_.get(), list.get());
    if (err != RD_KAFKA_RESP_ERR_NO_ERROR)
    {
        throw makeKafkaException(err, "resume",
                                 KafkaErrorCode::kConsumerError);
    }
}

void KafkaConsumerImpl::setRebalanceCallback(KafkaRebalanceCallback callback)
{
    std::lock_guard<std::mutex> lock(mutex_);
    rebalanceCallback_ = std::move(callback);
}

void KafkaConsumerImpl::setErrorCallback(KafkaExceptionCallback callback)
{
    std::lock_guard<std::mutex> lock(mutex_);
    errorCallback_ = std::move(callback);
}
}
}
