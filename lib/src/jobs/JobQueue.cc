#include <drogon/jobs/JobQueue.h>

#include <ultrantor/utils/Logger.h>

#include <algorithm>
#include <cmath>
#include <deque>
#include <optional>
#include <queue>
#include <random>
#include <stdexcept>
#include <thread>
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

constexpr int64_t kPriorityClamp = 1000000;

uint64_t priorityInverse(int priority)
{
    const int64_t clamped =
        std::clamp<int64_t>(static_cast<int64_t>(priority),
                            -kPriorityClamp,
                            kPriorityClamp);
    return static_cast<uint64_t>(kPriorityClamp - clamped);
}

std::chrono::milliseconds jitteredPollInterval(
    std::chrono::milliseconds base)
{
    const int64_t ms = base.count();
    if (ms <= 0)
        return base;
    const int64_t quarter = ms / 4;
    if (quarter <= 0)
        return base;
    thread_local std::mt19937_64 rng(
        std::random_device{}() ^
        (std::hash<std::thread::id>{}(std::this_thread::get_id()) << 32));
    std::uniform_int_distribution<int64_t> dist(-quarter, quarter);
    const int64_t value = ms + dist(rng);
    return std::chrono::milliseconds(value < 1 ? 1 : value);
}
}
// Default no-op lease renewal for JobStore implementations that do not
// override it (visibility leases are then not extended; long handlers
// may be re-claimed). Memory and Redis stores override this.
Task<void> JobStore::renew(const std::string &,
                           const std::string &,
                           std::chrono::seconds)
{
    co_return;
}

// Hard cap on the in-memory dead-letter queue. A persistently failing
// job type would otherwise grow `dead` without bound, and deadLetters()
// copies the whole queue on every call. Oldest entries are evicted
// first past the cap.
constexpr size_t kMaxMemoryDeadLetters = 1024;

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
    struct ExpiryEntry
    {
        SteadyTimePoint expiry{};
        uint64_t seq{0};
        std::string id;
    };
    struct ExpiryCmp
    {
        bool operator()(const ExpiryEntry &a, const ExpiryEntry &b) const
        {
            if (a.expiry != b.expiry)
                return a.expiry > b.expiry;
            return a.seq > b.seq;
        }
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
    std::priority_queue<ExpiryEntry,
                        std::vector<ExpiryEntry>,
                        ExpiryCmp>
        expiryHeap;
    uint64_t expirySeq{0};
    std::deque<Job> dead;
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
        while (!expiryHeap.empty() && expiryHeap.top().expiry <= now)
        {
            const ExpiryEntry top = expiryHeap.top();
            expiryHeap.pop();
            auto it = inflight.find(top.id);
            if (it == inflight.end() || it->second.expiry != top.expiry)
                continue;
            auto job = it->second.job;
            inflight.erase(it);
            pushReady(std::move(job));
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
    const auto expiry = now + impl_->visibility;
    impl_->inflight[taken.job->id] =
        Impl::InflightEntry{taken.job, expiry};
    impl_->expiryHeap.push(
        Impl::ExpiryEntry{expiry, impl_->expirySeq++, taken.job->id});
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
    // Bound the queue: evict oldest entries past the cap so a failing
    // job type cannot grow memory without limit.
    while (impl_->dead.size() > kMaxMemoryDeadLetters)
        impl_->dead.pop_front();
    co_return;
}

Task<void> MemoryJobStore::renew(const std::string &id,
                                 const std::string &,
                                 std::chrono::seconds ttl)
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto it = impl_->inflight.find(id);
    if (it == impl_->inflight.end())
        co_return;  // already acked/nacked/dead-lettered: nothing to do
    const auto expiry = std::chrono::steady_clock::now() + ttl;
    it->second.expiry = expiry;
    // Push a fresh expiry-heap entry; reapExpired skips the stale
    // entry for the previous expiry via its expiry-equality check.
    impl_->expiryHeap.push(
        Impl::ExpiryEntry{expiry, impl_->expirySeq++, id});
    co_return;
}

std::chrono::seconds MemoryJobStore::visibilityTimeout() const
{
    // Set once at construction and never mutated; safe to read without
    // the mutex.
    return impl_ ? impl_->visibility : std::chrono::seconds(60);
}

std::vector<Job> MemoryJobStore::deadLetters() const
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return std::vector<Job>(impl_->dead.begin(), impl_->dead.end());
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
    seqKey_ = keyPrefix_ + ":seq";
    memberKey_ = keyPrefix_ + ":member";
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

std::string payloadKeyOf(const std::string &prefix)
{
    return prefix + ":payload";
}

std::string jobIdOfMember(std::string_view member)
{
    const size_t first = member.find(':');
    if (first == std::string_view::npos)
        return std::string(member);
    const size_t second = member.find(':', first + 1);
    if (second == std::string_view::npos)
        return std::string(member);
    for (size_t i = 0; i < second; ++i)
    {
        const char c = member[i];
        if (c != ':' && (c < '0' || c > '9'))
            return std::string(member);
    }
    return std::string(member.substr(second + 1));
}

constexpr const char *kEnqueueScript =
    "local seq = redis.call('INCR', KEYS[3]) "
    "local seqStr = tostring(seq) "
    "while #seqStr < 20 do seqStr = '0' .. seqStr end "
    "local member = string.format('%07d:', tonumber(ARGV[3])) .. "
    "seqStr .. ':' .. ARGV[1] "
    "redis.call('HSET', KEYS[2], ARGV[1], ARGV[2]) "
    "redis.call('HSET', KEYS[4], ARGV[1], member) "
    "redis.call('ZADD', KEYS[1], ARGV[4], member) "
    "return member";

constexpr const char *kClaimScript =
    "local peek = redis.call('ZRANGE', KEYS[1], 0, 0, 'WITHSCORES') "
    "if not peek[1] then return nil end "
    "if tonumber(peek[2]) > tonumber(ARGV[1]) then return nil end "
    "local popped = redis.call('ZPOPMIN', KEYS[1]) "
    "if not popped[1] then return nil end "
    "local member = popped[1] "
    "local id = string.match(member, '^%d+:%d+:(.*)$') or member "
    "redis.call('HSET', KEYS[4], id, member) "
    "redis.call('ZADD', KEYS[2], ARGV[2], id) "
    "local payload = redis.call('HGET', KEYS[3], id) "
    "if not payload then "
    "redis.call('ZREM', KEYS[2], id) "
    "redis.call('HDEL', KEYS[4], id) "
    "return {id} end "
    "return {member, payload}";

constexpr const char *kReapScript =
    "local expired = redis.call('ZRANGEBYSCORE', KEYS[2], '-inf', "
    "ARGV[1], 'LIMIT', 0, 32) "
    "for i = 1, #expired do "
    "local m = redis.call('HGET', KEYS[3], expired[i]) or expired[i] "
    "redis.call('ZADD', KEYS[1], ARGV[1], m) "
    "redis.call('ZREM', KEYS[2], expired[i]) end "
    "return #expired";

constexpr const char *kAckScript =
    "redis.call('ZREM', KEYS[1], ARGV[1]) "
    "redis.call('HDEL', KEYS[2], ARGV[1]) "
    "redis.call('HDEL', KEYS[3], ARGV[1]) "
    "return 1";

constexpr const char *kNackScript =
    "local seq = redis.call('INCR', KEYS[3]) "
    "local seqStr = tostring(seq) "
    "while #seqStr < 20 do seqStr = '0' .. seqStr end "
    "local member = string.format('%07d:', tonumber(ARGV[3])) .. "
    "seqStr .. ':' .. ARGV[1] "
    "redis.call('HSET', KEYS[2], ARGV[1], ARGV[2]) "
    "redis.call('HSET', KEYS[4], ARGV[1], member) "
    "redis.call('ZADD', KEYS[1], ARGV[4], member) "
    "redis.call('ZREM', KEYS[5], ARGV[1]) "
    "return member";

constexpr const char *kDeadLetterScript =
    "redis.call('LPUSH', KEYS[1], ARGV[2]) "
    "redis.call('ZREM', KEYS[2], ARGV[1]) "
    "redis.call('HDEL', KEYS[3], ARGV[1]) "
    "redis.call('HDEL', KEYS[4], ARGV[1]) "
    "return 1";

// Extends the visibility lease (score) of an in-flight job only if it
// is still in-flight; a job already acked/reaped/dead-lettered is left
// untouched (returns 0) so renewal can never resurrect it.
constexpr const char *kRenewScript =
    "if redis.call('ZSCORE', KEYS[1], ARGV[1]) then "
    "redis.call('ZADD', KEYS[1], ARGV[2], ARGV[1]) "
    "return 1 end "
    "return 0";

Task<void> evalScript(const nosql::RedisClientPtr &client,
                      const char *script,
                      const std::vector<std::string> &keys,
                      const std::vector<std::string> &args,
                      nosql::RedisResult *out)
{
    std::string format = "EVAL %b %d %d";
    std::string scriptStr(script);
    std::vector<std::string> flat;
    flat.reserve(keys.size() + args.size());
    for (const auto &key : keys)
    {
        format += " %b";
        flat.push_back(key);
    }
    for (const auto &arg : args)
    {
        format += " %b";
        flat.push_back(arg);
    }
    std::optional<nosql::RedisResult> result;
    const size_t total = flat.size();
    auto arg2 = [&flat](size_t i) {
        return std::pair<const char *, size_t>(flat[i].data(),
                                               flat[i].size());
    };
    if (total == 4)
    {
        result = co_await client->execCommandCoro(
            format.c_str(),
            scriptStr.data(),
            scriptStr.size(),
            static_cast<int>(keys.size()),
            arg2(0).first,
            arg2(0).second,
            arg2(1).first,
            arg2(1).second,
            arg2(2).first,
            arg2(2).second,
            arg2(3).first,
            arg2(3).second);
    }
    else if (total == 5)
    {
        result = co_await client->execCommandCoro(
            format.c_str(),
            scriptStr.data(),
            scriptStr.size(),
            static_cast<int>(keys.size()),
            arg2(0).first,
            arg2(0).second,
            arg2(1).first,
            arg2(1).second,
            arg2(2).first,
            arg2(2).second,
            arg2(3).first,
            arg2(3).second,
            arg2(4).first,
            arg2(4).second);
    }
    else if (total == 6)
    {
        result = co_await client->execCommandCoro(
            format.c_str(),
            scriptStr.data(),
            scriptStr.size(),
            static_cast<int>(keys.size()),
            arg2(0).first,
            arg2(0).second,
            arg2(1).first,
            arg2(1).second,
            arg2(2).first,
            arg2(2).second,
            arg2(3).first,
            arg2(3).second,
            arg2(4).first,
            arg2(4).second,
            arg2(5).first,
            arg2(5).second);
    }
    else if (total == 8)
    {
        result = co_await client->execCommandCoro(
            format.c_str(),
            scriptStr.data(),
            scriptStr.size(),
            static_cast<int>(keys.size()),
            arg2(0).first,
            arg2(0).second,
            arg2(1).first,
            arg2(1).second,
            arg2(2).first,
            arg2(2).second,
            arg2(3).first,
            arg2(3).second,
            arg2(4).first,
            arg2(4).second,
            arg2(5).first,
            arg2(5).second,
            arg2(6).first,
            arg2(6).second,
            arg2(7).first,
            arg2(7).second);
    }
    else if (total == 9)
    {
        result = co_await client->execCommandCoro(
            format.c_str(),
            scriptStr.data(),
            scriptStr.size(),
            static_cast<int>(keys.size()),
            arg2(0).first,
            arg2(0).second,
            arg2(1).first,
            arg2(1).second,
            arg2(2).first,
            arg2(2).second,
            arg2(3).first,
            arg2(3).second,
            arg2(4).first,
            arg2(4).second,
            arg2(5).first,
            arg2(5).second,
            arg2(6).first,
            arg2(6).second,
            arg2(7).first,
            arg2(7).second);
    }
    else
    {
        throw std::runtime_error("RedisJobStore: unsupported EVAL arity");
    }
    if (out != nullptr)
        *out = *result;
    co_return;
}
}

Task<void> RedisJobStore::enqueue(Job job)
{
    requireRedisClient(client_);
    const std::string json = jobToJson(job);
    const TypeKeys &keys = keysFor(job.type);
    const std::string payloadKey = payloadKeyOf(keyPrefix_);
    const int64_t score = steadyToSystemMs(job.runAt);
    co_await evalScript(client_,
                        kEnqueueScript,
                        {keys.scheduled, payloadKey, seqKey_, memberKey_},
                        {job.id,
                         json,
                         std::to_string(priorityInverse(job.priority)),
                         std::to_string(score)},
                        nullptr);
    co_return;
}

Task<void> RedisJobStore::reapType(const std::string &type, int64_t nowMs)
{
    const TypeKeys &keys = keysFor(type);
    co_await evalScript(client_,
                        kReapScript,
                        {keys.scheduled, keys.inflight, memberKey_},
                        {std::to_string(nowMs)},
                        nullptr);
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
        const int64_t nowMs = systemNowMs();
        const int64_t expiryMs =
            nowMs +
            std::chrono::duration_cast<std::chrono::milliseconds>(
                visibilityTimeout_)
                .count();
        nosql::RedisResult claimed{nullptr};
        co_await evalScript(client_,
                            kClaimScript,
                            {keys.scheduled,
                             keys.inflight,
                             payloadKey,
                             memberKey_},
                            {std::to_string(nowMs),
                             std::to_string(expiryMs)},
                            &claimed);
        if (claimed.isNil())
            continue;
        auto claimedArray = claimed.asArray();
        if (claimedArray.size() == 1)
        {
            LOG_WARN << "RedisJobStore: scheduled job without payload: "
                     << claimedArray[0].asString();
            continue;
        }
        if (claimedArray.size() < 2)
            continue;
        const std::string member = claimedArray[0].asString();
        const std::string id = jobIdOfMember(member);
        const std::string_view text = claimedArray[1].asStringView();
        Job job;
        std::string error;
        if (!jobFromJson(text, job, &error))
        {
            LOG_ERROR << "RedisJobStore: poison job " << id << ": " << error;
            co_await evalScript(client_,
                                kDeadLetterScript,
                                {keys.dead,
                                 keys.inflight,
                                 payloadKey,
                                 memberKey_},
                                {id, std::string(text)},
                                nullptr);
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
    co_await evalScript(client_,
                        kAckScript,
                        {keys.inflight, payloadKey, memberKey_},
                        {id},
                        nullptr);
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
    const int64_t score = systemNowMs() + delay.count();
    co_await evalScript(client_,
                        kNackScript,
                        {keys.scheduled,
                         payloadKey,
                         seqKey_,
                         memberKey_,
                         keys.inflight},
                        {id,
                         json,
                         std::to_string(priorityInverse(job.priority)),
                         std::to_string(score)},
                        nullptr);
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
    co_await evalScript(client_,
                        kDeadLetterScript,
                        {keys.dead, keys.inflight, payloadKey, memberKey_},
                        {id, json},
                        nullptr);
    co_return;
}

Task<void> RedisJobStore::renew(const std::string &id,
                                const std::string &type,
                                std::chrono::seconds ttl)
{
    requireRedisClient(client_);
    const TypeKeys &keys = keysFor(type);
    const int64_t expiryMs =
        systemNowMs() +
        std::chrono::duration_cast<std::chrono::milliseconds>(ttl).count();
    co_await evalScript(client_,
                        kRenewScript,
                        {keys.inflight},
                        {id, std::to_string(expiryMs)},
                        nullptr);
    co_return;
}
struct JobQueue::Impl : std::enable_shared_from_this<JobQueue::Impl>
{
    std::shared_ptr<JobStore> store_;
    JobQueueConfig config_;
    ultrantor::EventLoop *loop_{nullptr};
    std::vector<std::string> claimTypes_;

    using Registry =
        std::unordered_map<std::string, JobHandler, std::hash<std::string>,
                           std::equal_to<std::string>>;
    mutable std::mutex registryMutex_;
    std::atomic<std::shared_ptr<const Registry>> registry_{
        std::make_shared<const Registry>()};
    std::atomic<bool> running_{false};
    // Number of worker coroutines currently alive. start() seeds this
    // to the worker count; each worker decrements it on exit. When the
    // last worker exits after stop(), running_ is cleared so
    // JobQueue::running() reports false once the queue has truly
    // drained (previously it stayed true forever after start()).
    std::atomic<size_t> activeWorkers_{0};
    alignas(64) std::atomic<bool> stopping_{false};
    alignas(64) std::atomic<uint64_t> enqueued_{0};
    alignas(64) std::atomic<uint64_t> completed_{0};
    alignas(64) std::atomic<uint64_t> failed_{0};
    alignas(64) std::atomic<uint64_t> deadLettered_{0};

    Task<void> runWorker();
    Task<void> processJob(Job &job);
    Task<void> failJob(Job &job, std::string reason);
    Task<void> deadLetterJob(Job &job, const std::string &reason);
    std::chrono::milliseconds backoffDelay(int attempts);
    // Background lease renewal: keeps an in-flight job's visibility
    // lease alive while its handler runs so a slow handler is not
    // re-claimed (and executed twice) by reapExpired. Runs until `done`
    // is set or the queue stops.
    Task<void> renewLease(std::string id,
                          std::string type,
                          std::chrono::seconds ttl,
                          long long intervalMs,
                          std::shared_ptr<std::atomic<bool>> done);
    void startLeaseRenewal(const std::string &id,
                           const std::string &type,
                           std::shared_ptr<std::atomic<bool>> done);
};

JobQueue::JobQueue(std::shared_ptr<JobStore> store,
                   JobQueueConfig config,
                   ultrantor::EventLoop *loop)
    : impl_(std::make_shared<Impl>())
{
    impl_->store_ = std::move(store);
    impl_->config_ = std::move(config);
    impl_->loop_ = loop;
}

JobQueue::~JobQueue()
{
    stop();
}

void JobQueue::registerHandler(std::string type, JobHandler handler)
{
    std::lock_guard<std::mutex> lock(impl_->registryMutex_);
    auto next = std::make_shared<Impl::Registry>(*impl_->registry_.load());
    (*next)[std::move(type)] = std::move(handler);
    impl_->registry_.store(std::move(next));
}

void JobQueue::start()
{
    auto impl = impl_;
    if (impl->running_.exchange(true))
        return;
    if (impl->loop_ == nullptr || !impl->store_)
    {
        LOG_ERROR << "JobQueue::start requires a store and an EventLoop";
        impl->running_.store(false);
        return;
    }
    impl->stopping_.store(false);
    if (!impl->config_.types.empty())
    {
        impl->claimTypes_ = impl->config_.types;
    }
    else
    {
        impl->claimTypes_.clear();
        for (const auto &entry : *impl->registry_.load())
            impl->claimTypes_.push_back(entry.first);
    }
    const size_t workers =
        impl->config_.workerCount == 0 ? 1 : impl->config_.workerCount;
    // Seed the live-worker count before launching so the last worker
    // to exit can detect the drain and clear running_.
    impl->activeWorkers_.store(workers, std::memory_order_release);
    for (size_t i = 0; i < workers; ++i)
        async_run([impl]() { return impl->runWorker(); });
}

void JobQueue::stop()
{
    if (impl_)
        impl_->stopping_.store(true, std::memory_order_release);
}

bool JobQueue::running() const
{
    return impl_ && impl_->running_.load(std::memory_order_relaxed);
}

uint64_t JobQueue::enqueuedCount() const
{
    return impl_ ? impl_->enqueued_.load(std::memory_order_relaxed) : 0;
}

uint64_t JobQueue::completedCount() const
{
    return impl_ ? impl_->completed_.load(std::memory_order_relaxed) : 0;
}

uint64_t JobQueue::failedCount() const
{
    return impl_ ? impl_->failed_.load(std::memory_order_relaxed) : 0;
}

uint64_t JobQueue::deadLetteredCount() const
{
    return impl_ ? impl_->deadLettered_.load(std::memory_order_relaxed) : 0;
}

Task<void> JobQueue::enqueue(Job job)
{
    auto impl = impl_;
    co_await impl->store_->enqueue(std::move(job));
    impl->enqueued_.fetch_add(1, std::memory_order_relaxed);
    co_return;
}

std::chrono::milliseconds JobQueue::Impl::backoffDelay(int attempts)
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
        thread_local std::mt19937_64 rng(
            std::random_device{}() ^
            (std::hash<std::thread::id>{}(std::this_thread::get_id())
             << 32));
        std::uniform_int_distribution<int64_t> dist(0, ms / 4);
        ms += dist(rng);
    }
    return std::chrono::milliseconds(ms < 0 ? 0 : ms);
}

Task<void> JobQueue::Impl::runWorker()
{
    auto self = shared_from_this();
    (void)self;
    // Decrement the live-worker count when this worker exits. The last
    // worker to exit (after stop()) clears running_ so running()
    // reports false once the queue has drained. Declared after `self`
    // so it is destroyed while `self` still guarantees Impl is alive.
    struct WorkerDrainGuard
    {
        Impl *impl;
        ~WorkerDrainGuard()
        {
            if (impl->activeWorkers_.fetch_sub(1,
                                               std::memory_order_acq_rel) ==
                    1 &&
                impl->stopping_.load(std::memory_order_acquire))
                impl->running_.store(false, std::memory_order_release);
        }
    } drainGuard{this};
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
            co_await sleepCoro(loop_,
                               jitteredPollInterval(config_.pollInterval));
            continue;
        }
        if (!job.has_value())
        {
            co_await sleepCoro(loop_,
                               jitteredPollInterval(config_.pollInterval));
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

Task<void> JobQueue::Impl::processJob(Job &job)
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
    // Keep the visibility lease alive while the handler runs: a handler
    // that outlives the visibility timeout would otherwise be re-claimed
    // by reapExpired and executed a second time, concurrently with the
    // first. The renewal coroutine stops as soon as the handler returns.
    auto leaseRenewalDone = std::make_shared<std::atomic<bool>>(false);
    startLeaseRenewal(job.id, job.type, leaseRenewalDone);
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
    // Handler finished: stop renewing before ack/nack/dead-letter so a
    // lease is never extended for a job about to be released.
    leaseRenewalDone->store(true, std::memory_order_release);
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

Task<void> JobQueue::Impl::renewLease(std::string id,
                                      std::string type,
                                      std::chrono::seconds ttl,
                                      long long intervalMs,
                                      std::shared_ptr<std::atomic<bool>> done)
{
    // Renew at half the visibility interval so the lease is refreshed
    // before it can expire. Stop as soon as the handler is done or the
    // queue is stopping; never renew a job that has been released.
    while (!done->load(std::memory_order_acquire) &&
           !stopping_.load(std::memory_order_acquire))
    {
        co_await sleepCoro(loop_, std::chrono::milliseconds(intervalMs));
        if (done->load(std::memory_order_acquire) ||
            stopping_.load(std::memory_order_acquire))
            break;
        try
        {
            co_await store_->renew(id, type, ttl);
        }
        catch (const std::exception &err)
        {
            LOG_WARN << "JobQueue: lease renewal failed for job " << id
                     << ": " << err.what();
            break;
        }
        catch (...)
        {
            break;
        }
    }
    co_return;
}

void JobQueue::Impl::startLeaseRenewal(const std::string &id,
                                       const std::string &type,
                                       std::shared_ptr<std::atomic<bool>> done)
{
    if (!store_ || !loop_)
        return;
    const std::chrono::seconds ttl = store_->visibilityTimeout();
    const long long ttlMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(ttl).count();
    if (ttlMs <= 0)
        return;  // no positive visibility lease to renew
    const long long intervalMs = ttlMs / 2;
    if (intervalMs <= 0)
        return;
    auto self = shared_from_this();
    async_run([self, id, type, ttl, intervalMs, done]() {
        return self->renewLease(id, type, ttl, intervalMs, done);
    });
}

Task<void> JobQueue::Impl::failJob(Job &job, std::string reason)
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

Task<void> JobQueue::Impl::deadLetterJob(Job &job, const std::string &reason)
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
