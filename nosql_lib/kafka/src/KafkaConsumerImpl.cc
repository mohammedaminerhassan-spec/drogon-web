#include "KafkaConsumerImpl.h"

#include <trantor/utils/Logger.h>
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
    trantor::EventLoop *loop)
{
    return std::make_shared<KafkaConsumerImpl>(config, loop);
}

KafkaConsumerImpl::KafkaConsumerImpl(const KafkaConsumerConfig &config,
                                     trantor::EventLoop *loop)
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
                    self->pollOnce();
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
    if (event != KafkaRebalanceEvent::kAssigned)
    {
        // Prune stored offsets for partitions this consumer no longer
        // owns, so a later commit() cannot submit offsets for them.
        // Done before the user callback so commits made inside it do
        // not resurrect revoked partitions.
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto &tp : tps)
        {
            auto topicIt = storedOffsets_.find(tp.topic);
            if (topicIt == storedOffsets_.end())
                continue;
            topicIt->second.erase(tp.partition);
            if (topicIt->second.empty())
                storedOffsets_.erase(topicIt);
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

void KafkaConsumerImpl::pollOnce()
{
    rd_kafka_message_t *message =
        rd_kafka_consumer_poll(rk_.get(), pollTimeoutMs_);
    if (!message)
    {
        return;
    }
    if (message->err == RD_KAFKA_RESP_ERR__PARTITION_EOF)
    {
        rd_kafka_message_destroy(message);
        return;
    }
    if (message->err != RD_KAFKA_RESP_ERR_NO_ERROR)
    {
        auto error = makeKafkaException(message->err, "consume poll",
                                        KafkaErrorCode::kConsumerError);
        LOG_ERROR << error.what();
        rd_kafka_message_destroy(message);
        reportError(error);
        return;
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
        // Store the offset only after the handler completes successfully
        // on the loop thread. Storing it here (before delivery) made
        // commit() acknowledge messages that were still queued, had
        // thrown, or were lost with a crashed handler: at-most-once
        // loss. The weak_ptr keeps the offset bookkeeping safe if the
        // consumer is destroyed while the delivery is still queued.
        // Known limitation: if a handler throws for offset N and a later
        // message N+1 on the same partition succeeds, committing the
        // later offset still skips N. That gap is inherent without a
        // contiguous-watermark API on the handler side.
        std::weak_ptr<KafkaConsumerImpl> weakSelf = weak_from_this();
        const std::string topic = out.topic;
        const int32_t partition = message->partition;
        const int64_t nextOffset = message->offset + 1;
        loop_->queueInLoop([weakSelf,
                            callback = std::move(callback),
                            msg = std::move(out),
                            topic,
                            partition,
                            nextOffset]() mutable {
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
                    std::lock_guard<std::mutex> lock(self->mutex_);
                    self->storedOffsets_[topic][partition] = nextOffset;
                }
            }
        });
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
            storedOffsets_[out.topic][message->partition] =
                message->offset + 1;
        }
    }
    rd_kafka_message_destroy(message);
}

kafka_internal::TopicPartitionListPtr
KafkaConsumerImpl::buildStoredOffsetList()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (storedOffsets_.empty())
    {
        return nullptr;
    }
    size_t totalPartitions = 0;
    for (const auto &[topic, partitions] : storedOffsets_)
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
    for (const auto &[topic, partitions] : storedOffsets_)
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
