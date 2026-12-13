#include <drogon/jobs/JobQueue.h>

#include <trantor/utils/Logger.h>

#include <algorithm>
#include <cmath>
#include <queue>
#include <stdexcept>
#include <utility>

namespace drogon
{
namespace jobs
{

std::string jobToJson(const Job &job)
{
    JsonValue root(JsonValue::Type::Object);
    root["id"] = JsonValue(job.id);
    root["type"] = JsonValue(job.type);
    root["payload"] = job.payload;
    root["priority"] = JsonValue(job.priority);
    root["attempts"] = JsonValue(job.attempts);
    root["maxAttempts"] = JsonValue(job.maxAttempts);
    const auto steadyDelta =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            job.runAt - std::chrono::steady_clock::now());
    const auto sysTp = std::chrono::system_clock::now() + steadyDelta;
    const int64_t runAtMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            sysTp.time_since_epoch())
            .count();
    root["runAtMs"] = JsonValue(runAtMs);
    if (job.deadline.has_value() && job.deadline->hasDeadline())
        root["deadline"] = JsonValue(job.deadline->toHeaderValue());
    return root.toJsonString();
}

bool jobFromJson(std::string_view text, Job &out, std::string *errorOut)
{
    JsonValue parsed;
    std::string parseError;
    if (!JsonValue::tryParse(text, parsed, &parseError))
    {
        if (errorOut != nullptr)
            *errorOut = "job JSON parse failed: " + parseError;
        return false;
    }
    if (!parsed.isObject())
    {
        if (errorOut != nullptr)
            *errorOut = "job JSON is not an object";
        return false;
    }

    Job job;
    const JsonValue &id = parsed["id"];
    if (!id.isString() || id.asString().empty())
    {
        if (errorOut != nullptr)
            *errorOut = "job JSON missing string field: id";
        return false;
    }
    job.id = id.asString();
    const JsonValue &type = parsed["type"];
    if (!type.isString() || type.asString().empty())
    {
        if (errorOut != nullptr)
            *errorOut = "job JSON missing string field: type";
        return false;
    }
    job.type = type.asString();
    const JsonValue &payload = parsed["payload"];
    job.payload = payload.isNull() ? JsonValue() : payload;
    const JsonValue &priority = parsed["priority"];
    if (priority.isIntegral())
        job.priority = priority.asInt();
    const JsonValue &attempts = parsed["attempts"];
    if (attempts.isIntegral())
        job.attempts = attempts.asInt();
    const JsonValue &maxAttempts = parsed["maxAttempts"];
    if (maxAttempts.isIntegral())
        job.maxAttempts = maxAttempts.asInt();
    const JsonValue &runAtMs = parsed["runAtMs"];
    if (runAtMs.isIntegral())
    {
        const auto sysTp = std::chrono::system_clock::time_point(
            std::chrono::duration_cast<
                std::chrono::system_clock::duration>(
                std::chrono::milliseconds(runAtMs.asInt64())));
        job.runAt = std::chrono::steady_clock::now() +
                    (sysTp - std::chrono::system_clock::now());
    }
    const JsonValue &deadline = parsed["deadline"];
    if (deadline.isString())
    {
        const std::string header = deadline.asString();
        job.deadline = Deadline::fromHeaderValue(header);
    }
    out = std::move(job);
    return true;
}

#if defined(__cpp_impl_coroutine)

namespace
{
using SteadyTimePoint = std::chrono::steady_clock::time_point;

int64_t systemNowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

int64_t steadyToSystemMs(SteadyTimePoint tp)
{
    const auto delta = std::chrono::duration_cast<std::chrono::milliseconds>(
        tp - std::chrono::steady_clock::now());
    return systemNowMs() + delta.count();
}

int64_t priorityAdjMs(int priority)
{
    return std::clamp<int64_t>(static_cast<int64_t>(priority), 0, 60000);
}
}
struct MemoryJobStore::Impl
{
    struct ReadyEntry
    {
        int priority{0};
        uint64_t seq{0};
        std::shared_ptr<Job> job;
    };
    struct ReadyCmp
    {
        bool operator()(const ReadyEntry &a, const ReadyEntry &b) const
        {
            if (a.priority != b.priority)
                return a.priority < b.priority;
            return a.seq > b.seq;
        }
    };
    struct DelayedEntry
    {
        SteadyTimePoint runAt{};
        uint64_t seq{0};
        std::shared_ptr<Job> job;
    };
    struct DelayedCmp
    {
        bool operator()(const DelayedEntry &a, const DelayedEntry &b) const
        {
            if (a.runAt != b.runAt)
                return a.runAt > b.runAt;
            return a.seq > b.seq;
        }
    };
    struct InflightEntry
    {
        std::shared_ptr<Job> job;
        SteadyTimePoint expiry{};
    };

    mutable std::mutex mutex;
    std::unordered_map<std::string,
                       std::priority_queue<ReadyEntry,
                                           std::vector<ReadyEntry>,
                                           ReadyCmp>>
        ready;
    std::priority_queue<DelayedEntry,
                        std::vector<DelayedEntry>,
                        DelayedCmp>
        delayed;
    std::unordered_map<std::string, InflightEntry> inflight;
    std::vector<Job> dead;
    uint64_t seq{0};
    std::chrono::seconds visibility{60};

    void pushReady(std::shared_ptr<Job> job)
    {
        const std::string type = job->type;
        ready[type].push(ReadyEntry{job->priority, seq++, std::move(job)});
    }
    void promoteDue(SteadyTimePoint now)
    {
        while (!delayed.empty() && delayed.top().runAt <= now)
        {
            auto entry = delayed.top();
            delayed.pop();
            pushReady(std::move(entry.job));
        }
    }
    void reapExpired(SteadyTimePoint now)
    {
        for (auto it = inflight.begin(); it != inflight.end();)
        {
            if (it->second.expiry <= now)
            {
                auto job = it->second.job;
                it = inflight.erase(it);
                pushReady(std::move(job));
            }
            else
            {
                ++it;
            }
        }
    }
};

MemoryJobStore::MemoryJobStore(std::chrono::seconds visibilityTimeout)
    : impl_(std::make_shared<Impl>())
{
    impl_->visibility = visibilityTimeout;
}

Task<void> MemoryJobStore::enqueue(Job job)
{
    auto held = std::make_shared<Job>(std::move(job));
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto now = std::chrono::steady_clock::now();
    if (held->runAt <= now)
        impl_->pushReady(std::move(held));
    else
        impl_->delayed.push(
            Impl::DelayedEntry{held->runAt, impl_->seq++, std::move(held)});
    co_return;
}

Task<std::optional<Job>> MemoryJobStore::claimNext(
    const std::vector<std::string> &types)
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto now = std::chrono::steady_clock::now();
    impl_->promoteDue(now);
    impl_->reapExpired(now);

    Impl::ReadyEntry *best = nullptr;
    std::string bestType;
    for (const auto &type : types)
    {
        const auto it = impl_->ready.find(type);
        if (it == impl_->ready.end() || it->second.empty())
            continue;
        const Impl::ReadyEntry &top = it->second.top();
        if (best == nullptr || top.priority > best->priority ||
            (top.priority == best->priority && top.seq < best->seq))
        {
            best = const_cast<Impl::ReadyEntry *>(&top);
            bestType = type;
        }
    }
    if (best == nullptr)
        co_return std::nullopt;

    const auto chosenType = bestType;
    Impl::ReadyEntry taken = std::move(*best);
    impl_->ready[chosenType].pop();
    impl_->inflight[taken.job->id] = Impl::InflightEntry{
        taken.job, now + impl_->visibility};
    co_return std::optional<Job>(*taken.job);
}

Task<void> MemoryJobStore::ack(const std::string &id, const std::string &)
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->inflight.erase(id);
    co_return;
}

Task<void> MemoryJobStore::nack(const std::string &id,
                                const std::string &,
                                Job job,
                                std::chrono::milliseconds delay)
{
    auto held = std::make_shared<Job>(std::move(job));
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->inflight.erase(id);
    held->runAt = std::chrono::steady_clock::now() + delay;
    if (delay.count() <= 0)
        impl_->pushReady(std::move(held));
    else
        impl_->delayed.push(
            Impl::DelayedEntry{held->runAt, impl_->seq++, std::move(held)});
    co_return;
}

Task<void> MemoryJobStore::deadLetter(const std::string &id,
                                      const std::string &,
                                      const Job &job)
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->inflight.erase(id);
    impl_->dead.push_back(job);
    co_return;
}

std::vector<Job> MemoryJobStore::deadLetters() const
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->dead;
}

size_t MemoryJobStore::readyCount() const
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    size_t total = 0;
    for (const auto &entry : impl_->ready)
        total += entry.second.size();
    return total;
}

size_t MemoryJobStore::inflightCount() const
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->inflight.size();
}
RedisJobStore::RedisJobStore(nosql::RedisClientPtr client,
                             std::string keyPrefix,
                             std::chrono::seconds visibilityTimeout)
    : client_(std::move(client)),
      keyPrefix_(std::move(keyPrefix)),
      visibilityTimeout_(visibilityTimeout)
{
    if (!client_)
        LOG_ERROR << "RedisJobStore created with a null Redis client";
}

const RedisJobStore::TypeKeys &RedisJobStore::keysFor(const std::string &type)
{
    {
        std::lock_guard<std::mutex> lock(keysMutex_);
        const auto it = keysCache_.find(type);
        if (it != keysCache_.end())
            return it->second;
    }
    TypeKeys keys;
    keys.scheduled = keyPrefix_ + ":scheduled:" + type;
    keys.inflight = keyPrefix_ + ":inflight:" + type;
    keys.dead = keyPrefix_ + ":dead:" + type;
    std::lock_guard<std::mutex> lock(keysMutex_);
    const auto inserted = keysCache_.emplace(type, std::move(keys));
    return inserted.first->second;
}

namespace
{
void requireRedisClient(const nosql::RedisClientPtr &client)
{
    if (!client)
        throw std::runtime_error("RedisJobStore: null Redis client");
}

bool parseScore(const nosql::RedisResult &result, int64_t &out)
{
    try
    {
        out = std::stoll(result.asString());
        return true;
    }
    catch (...)
    {
        return false;
    }
}

std::string payloadKeyOf(const std::string &prefix)
{
    return prefix + ":payload";
}
}

Task<void> RedisJobStore::enqueue(Job job)
{
    requireRedisClient(client_);
    const std::string json = jobToJson(job);
    const TypeKeys &keys = keysFor(job.type);
    const std::string payloadKey = payloadKeyOf(keyPrefix_);
    const int64_t score =
        steadyToSystemMs(job.runAt) - priorityAdjMs(job.priority);
    co_await client_->execCommandCoro("HSET %s %s %b",
                                      payloadKey,
                                      job.id,
                                      json.data(),
                                      json.size());
    co_await client_->execCommandCoro("ZADD %s %lld %s",
                                      keys.scheduled,
                                      score,
                                      job.id);
    co_return;
}

Task<void> RedisJobStore::reapType(const std::string &type, int64_t nowMs)
{
    const TypeKeys &keys = keysFor(type);
    auto expired = co_await client_->execCommandCoro(
        "ZRANGEBYSCORE %s -inf %lld LIMIT 0 32", keys.inflight, nowMs);
    if (expired.isNil())
        co_return;
    for (auto &member : expired.asArray())
    {
        const std::string id = member.asString();
        co_await client_->execCommandCoro("ZADD %s %lld %s",
                                          keys.scheduled,
                                          nowMs,
                                          id);
        co_await client_->execCommandCoro("ZREM %s %s", keys.inflight, id);
    }
    co_return;
}

Task<std::optional<Job>> RedisJobStore::claimNext(
    const std::vector<std::string> &types)
{
    requireRedisClient(client_);
    const std::string payloadKey = payloadKeyOf(keyPrefix_);
    for (const auto &type : types)
    {
        co_await reapType(type, systemNowMs());
        const TypeKeys &keys = keysFor(type);

        auto peek = co_await client_->execCommandCoro(
            "ZRANGE %s 0 0 WITHSCORES", keys.scheduled);
        if (peek.isNil())
            continue;
        auto peekArray = peek.asArray();
        if (peekArray.size() < 2)
            continue;
        int64_t peekScore = 0;
        if (!parseScore(peekArray[1], peekScore))
        {
            LOG_WARN << "RedisJobStore: unparseable schedule score for type "
                     << type;
            continue;
        }
        if (peekScore > systemNowMs())
            continue;

        auto popped = co_await client_->execCommandCoro("ZPOPMIN %s 1",
                                                        keys.scheduled);
        if (popped.isNil())
            continue;
        auto poppedArray = popped.asArray();
        if (poppedArray.size() < 2)
            continue;
        const std::string id = poppedArray[0].asString();
        int64_t poppedScore = 0;
        if (!parseScore(poppedArray[1], poppedScore))
        {
            LOG_ERROR << "RedisJobStore: unparseable popped score, job "
                         "dropped: "
                      << id;
            co_await client_->execCommandCoro("HDEL %s %s", payloadKey, id);
            continue;
        }
        if (poppedScore > systemNowMs())
        {
            co_await client_->execCommandCoro("ZADD %s %lld %s",
                                              keys.scheduled,
                                              poppedScore,
                                              id);
            continue;
        }

        const int64_t expiryMs =
            systemNowMs() +
            std::chrono::duration_cast<std::chrono::milliseconds>(
                visibilityTimeout_)
                .count();
        co_await client_->execCommandCoro("ZADD %s %lld %s",
                                          keys.inflight,
                                          expiryMs,
                                          id);
        auto payload = co_await client_->execCommandCoro("HGET %s %s",
                                                         payloadKey,
                                                         id);
        if (payload.isNil())
        {
            LOG_WARN << "RedisJobStore: scheduled job without payload: "
                     << id;
            co_await client_->execCommandCoro("ZREM %s %s", keys.inflight, id);
            continue;
        }
        const std::string_view text = payload.asStringView();
        Job job;
        std::string error;
        if (!jobFromJson(text, job, &error))
        {
            LOG_ERROR << "RedisJobStore: poison job " << id << ": " << error;
            co_await client_->execCommandCoro("LPUSH %s %b",
                                              keys.dead,
                                              text.data(),
                                              text.size());
            co_await client_->execCommandCoro("ZREM %s %s", keys.inflight, id);
            co_await client_->execCommandCoro("HDEL %s %s", payloadKey, id);
            continue;
        }
        co_return job;
    }
    co_return std::nullopt;
}

Task<void> RedisJobStore::ack(const std::string &id, const std::string &type)
{
    requireRedisClient(client_);
    const TypeKeys &keys = keysFor(type);
    const std::string payloadKey = payloadKeyOf(keyPrefix_);
    co_await client_->execCommandCoro("ZREM %s %s", keys.inflight, id);
    co_await client_->execCommandCoro("HDEL %s %s", payloadKey, id);
    co_return;
}

Task<void> RedisJobStore::nack(const std::string &id,
                               const std::string &type,
                               Job job,
                               std::chrono::milliseconds delay)
{
    requireRedisClient(client_);
    const TypeKeys &keys = keysFor(type);
    const std::string payloadKey = payloadKeyOf(keyPrefix_);
    job.runAt = std::chrono::steady_clock::now() + delay;
    const std::string json = jobToJson(job);
    const int64_t score = systemNowMs() + delay.count() -
                          priorityAdjMs(job.priority);
    co_await client_->execCommandCoro("HSET %s %s %b",
                                      payloadKey,
                                      id,
                                      json.data(),
                                      json.size());
    co_await client_->execCommandCoro("ZADD %s %lld %s",
                                      keys.scheduled,
                                      score,
                                      id);
    co_await client_->execCommandCoro("ZREM %s %s", keys.inflight, id);
    co_return;
}

Task<void> RedisJobStore::deadLetter(const std::string &id,
                                     const std::string &type,
                                     const Job &job)
{
    requireRedisClient(client_);
    const TypeKeys &keys = keysFor(type);
    const std::string payloadKey = payloadKeyOf(keyPrefix_);
    const std::string json = jobToJson(job);
    co_await client_->execCommandCoro("LPUSH %s %b",
                                      keys.dead,
                                      json.data(),
                                      json.size());
    co_await client_->execCommandCoro("ZREM %s %s", keys.inflight, id);
    co_await client_->execCommandCoro("HDEL %s %s", payloadKey, id);
    co_return;
}
JobQueue::JobQueue(std::shared_ptr<JobStore> store,
                   JobQueueConfig config,
                   trantor::EventLoop *loop)
    : store_(std::move(store)), config_(std::move(config)), loop_(loop)
{
    const auto seed = std::chrono::steady_clock::now()
                          .time_since_epoch()
                          .count() ^
                      static_cast<uint64_t>(
                          reinterpret_cast<uintptr_t>(this));
    jitterRng_.seed(static_cast<std::mt19937_64::result_type>(seed));
}

JobQueue::~JobQueue()
{
    stop();
}

void JobQueue::registerHandler(std::string type, JobHandler handler)
{
    std::lock_guard<std::mutex> lock(registryMutex_);
    auto next = std::make_shared<Registry>(*registry_.load());
    (*next)[std::move(type)] = std::move(handler);
    registry_.store(std::move(next));
}

void JobQueue::start()
{
    if (running_.exchange(true))
        return;
    if (loop_ == nullptr || !store_)
    {
        LOG_ERROR << "JobQueue::start requires a store and an EventLoop";
        running_.store(false);
        return;
    }
    stopping_.store(false);
    if (!config_.types.empty())
    {
        claimTypes_ = config_.types;
    }
    else
    {
        claimTypes_.clear();
        for (const auto &entry : *registry_.load())
            claimTypes_.push_back(entry.first);
    }
    const size_t workers = config_.workerCount == 0 ? 1 : config_.workerCount;
    for (size_t i = 0; i < workers; ++i)
        async_run([this]() { return runWorker(); });
}

void JobQueue::stop()
{
    stopping_.store(true, std::memory_order_release);
}

Task<void> JobQueue::enqueue(Job job)
{
    co_await store_->enqueue(std::move(job));
    enqueued_.fetch_add(1, std::memory_order_relaxed);
    co_return;
}

std::chrono::milliseconds JobQueue::backoffDelay(int attempts)
{
    double value = static_cast<double>(config_.backoffBase.count());
    for (int i = 1; i < attempts; ++i)
    {
        value *= config_.backoffMultiplier;
        if (value >= static_cast<double>(config_.backoffMax.count()))
            break;
    }
    const double capped =
        (std::min)(value,
                   static_cast<double>(config_.backoffMax.count()));
    int64_t ms = static_cast<int64_t>(std::llround(capped));
    if (config_.jitter && ms > 0)
    {
        std::uniform_int_distribution<int64_t> dist(0, ms / 4);
        ms += dist(jitterRng_);
    }
    return std::chrono::milliseconds(ms < 0 ? 0 : ms);
}

Task<void> JobQueue::runWorker()
{
    while (!stopping_.load(std::memory_order_relaxed))
    {
        std::optional<Job> job;
        bool claimFailed = false;
        try
        {
            job = co_await store_->claimNext(claimTypes_);
        }
        catch (const std::exception &err)
        {
            LOG_ERROR << "JobQueue: claim failed: " << err.what();
            claimFailed = true;
        }
        catch (...)
        {
            LOG_ERROR << "JobQueue: claim failed with unknown exception";
            claimFailed = true;
        }
        if (claimFailed)
        {
            co_await sleepCoro(loop_, config_.pollInterval);
            continue;
        }
        if (!job.has_value())
        {
            co_await sleepCoro(loop_, config_.pollInterval);
            continue;
        }
        if (stopping_.load(std::memory_order_relaxed))
        {
            try
            {
                const std::string id = job->id;
                const std::string type = job->type;
                co_await store_->nack(id,
                                      type,
                                      std::move(job.value()),
                                      std::chrono::milliseconds(0));
            }
            catch (const std::exception &err)
            {
                LOG_ERROR << "JobQueue: shutdown nack failed: " << err.what();
            }
            catch (...)
            {
                LOG_ERROR << "JobQueue: shutdown nack failed (unknown)";
            }
            break;
        }
        co_await processJob(job.value());
    }
    co_return;
}

Task<void> JobQueue::processJob(Job &job)
{
    if (job.deadline.has_value() && job.deadline->expired())
    {
        co_await deadLetterJob(job, "deadline expired");
        co_return;
    }
    const auto registry = registry_.load();
    const auto it = registry->find(job.type);
    if (it == registry->end())
    {
        co_await failJob(job, "no handler registered for type " + job.type);
        co_return;
    }
    const JobContext context{job, std::chrono::steady_clock::now()};
    std::string handlerError;
    bool handlerFailed = false;
    try
    {
        co_await it->second(context);
    }
    catch (const std::exception &err)
    {
        handlerFailed = true;
        handlerError = err.what() != nullptr ? err.what() : "handler exception";
    }
    catch (...)
    {
        handlerFailed = true;
        handlerError = "unknown handler exception";
    }
    if (handlerFailed)
    {
        co_await failJob(job, handlerError);
        co_return;
    }
    try
    {
        co_await store_->ack(job.id, job.type);
    }
    catch (const std::exception &err)
    {
        LOG_ERROR << "JobQueue: ack failed for job " << job.id << ": "
                  << err.what();
    }
    catch (...)
    {
        LOG_ERROR << "JobQueue: ack failed for job " << job.id
                  << " (unknown exception)";
    }
    completed_.fetch_add(1, std::memory_order_relaxed);
    co_return;
}

Task<void> JobQueue::failJob(Job &job, std::string reason)
{
    job.attempts += 1;
    failed_.fetch_add(1, std::memory_order_relaxed);
    const int maxAttempts =
        job.maxAttempts > 0 ? job.maxAttempts : config_.maxAttempts;
    if (job.attempts >= maxAttempts)
    {
        co_await deadLetterJob(job, reason);
        co_return;
    }
    const auto delay = backoffDelay(job.attempts);
    const std::string id = job.id;
    const std::string type = job.type;
    try
    {
        co_await store_->nack(id,
                              type,
                              std::move(job),
                              delay);
    }
    catch (const std::exception &err)
    {
        LOG_ERROR << "JobQueue: nack failed for job " << id << ": "
                  << err.what() << " (reason: " << reason << ")";
    }
    catch (...)
    {
        LOG_ERROR << "JobQueue: nack failed for job " << id
                  << " (reason: " << reason << ")";
    }
    co_return;
}

Task<void> JobQueue::deadLetterJob(Job &job, const std::string &reason)
{
    LOG_WARN << "JobQueue: dead-lettering job " << job.id << " type "
             << job.type << " after " << job.attempts
             << " attempt(s): " << reason;
    try
    {
        co_await store_->deadLetter(job.id, job.type, job);
        deadLettered_.fetch_add(1, std::memory_order_relaxed);
    }
    catch (const std::exception &err)
    {
        LOG_ERROR << "JobQueue: dead-letter failed for job " << job.id
                  << ": " << err.what();
    }
    catch (...)
    {
        LOG_ERROR << "JobQueue: dead-letter failed for job " << job.id
                  << " (unknown exception)";
    }
    co_return;
}

#endif

}
}
