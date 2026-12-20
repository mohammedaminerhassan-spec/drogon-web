#pragma once

#include <drogon/exports.h>
#include <drogon/JsonValue.h>
#include <drogon/utils/Deadline.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#if defined(__cpp_impl_coroutine)
#include <drogon/nosql/RedisClient.h>
#include <drogon/utils/coroutine.h>
#include <ultrantor/net/EventLoop.h>

#include <atomic>
#include <mutex>
#include <random>
#endif

namespace drogon
{
namespace jobs
{

struct Job
{
    std::string id;
    std::string type;
    JsonValue payload;
    int priority{0};
    int attempts{0};
    int maxAttempts{0};
    std::optional<Deadline> deadline;
    std::chrono::steady_clock::time_point runAt{
        std::chrono::steady_clock::now()};
};
std::string jobToJson(const Job &job);
bool jobFromJson(std::string_view text, Job &out,
                 std::string *errorOut = nullptr);

#if defined(__cpp_impl_coroutine)

struct JobContext
{
    const Job &job;
    std::chrono::steady_clock::time_point claimedAt;
};

using JobHandler = std::function<Task<void>(JobContext)>;
class JobStore
{
  public:
    virtual ~JobStore() = default;
    virtual Task<void> enqueue(Job job) = 0;
    virtual Task<std::optional<Job>> claimNext(
        const std::vector<std::string> &types) = 0;
    virtual Task<void> ack(const std::string &id,
                           const std::string &type) = 0;
    virtual Task<void> nack(const std::string &id,
                            const std::string &type,
                            Job job,
                            std::chrono::milliseconds delay) = 0;
    virtual Task<void> deadLetter(const std::string &id,
                                  const std::string &type,
                                  const Job &job) = 0;
    virtual Task<void> renew(const std::string &id,
                             const std::string &type,
                             std::chrono::seconds ttl);
    virtual std::chrono::seconds visibilityTimeout() const
    {
        return std::chrono::seconds(60);
    }
};
class DROGON_EXPORT MemoryJobStore : public JobStore
{
  public:
    explicit MemoryJobStore(
        std::chrono::seconds visibilityTimeout = std::chrono::seconds(60));
    Task<void> enqueue(Job job) override;
    Task<std::optional<Job>> claimNext(
        const std::vector<std::string> &types) override;
    Task<void> ack(const std::string &id,
                   const std::string &type) override;
    Task<void> nack(const std::string &id,
                    const std::string &type,
                    Job job,
                    std::chrono::milliseconds delay) override;
    Task<void> deadLetter(const std::string &id,
                          const std::string &type,
                          const Job &job) override;
    Task<void> renew(const std::string &id,
                     const std::string &type,
                     std::chrono::seconds ttl) override;
    std::chrono::seconds visibilityTimeout() const override;
    std::vector<Job> deadLetters() const;
    size_t readyCount() const;
    size_t inflightCount() const;

  private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};
/// Redis-backed job store. Scheduled jobs live in a ZSET scored by
/// their run time (epoch milliseconds), so claimNext() pops strictly
/// by scheduled time. Job::priority is encoded in the zero-padded
/// member-name prefix and therefore only breaks ties between jobs
/// whose run-time scores are exactly equal (same millisecond); it does
/// NOT reorder jobs scheduled at different times. MemoryJobStore, by
/// contrast, honors priority fully. Fold priority into the score only
/// together with a protocol change to the claim/reap scripts, since
/// those scripts compare raw scores against the wall clock.
class DROGON_EXPORT RedisJobStore : public JobStore
{
  public:
    explicit RedisJobStore(
        nosql::RedisClientPtr client,
        std::string keyPrefix = "drogon:jobs",
        std::chrono::seconds visibilityTimeout = std::chrono::seconds(60));
    Task<void> enqueue(Job job) override;
    Task<std::optional<Job>> claimNext(
        const std::vector<std::string> &types) override;
    Task<void> ack(const std::string &id,
                   const std::string &type) override;
    Task<void> nack(const std::string &id,
                    const std::string &type,
                    Job job,
                    std::chrono::milliseconds delay) override;
    Task<void> deadLetter(const std::string &id,
                          const std::string &type,
                          const Job &job) override;
    Task<void> renew(const std::string &id,
                     const std::string &type,
                     std::chrono::seconds ttl) override;
    std::chrono::seconds visibilityTimeout() const override
    {
        return visibilityTimeout_;
    }

  private:
    struct TypeKeys
    {
        std::string scheduled;
        std::string inflight;
        std::string dead;
    };
    TypeKeys keysFor(const std::string &type);
    Task<void> reapType(const std::string &type, int64_t nowMs);

    nosql::RedisClientPtr client_;
    std::string keyPrefix_;
    std::string seqKey_;
    std::string memberKey_;
    std::chrono::seconds visibilityTimeout_;
    mutable std::mutex keysMutex_;
    std::unordered_map<std::string, TypeKeys> keysCache_;
};

struct JobQueueConfig
{
    size_t workerCount{1};
    std::chrono::milliseconds pollInterval{200};
    int maxAttempts{3};
    std::chrono::milliseconds backoffBase{1000};
    double backoffMultiplier{2.0};
    std::chrono::milliseconds backoffMax{60000};
    bool jitter{true};
    std::vector<std::string> types;
};
class DROGON_EXPORT JobQueue
{
  public:
    JobQueue(std::shared_ptr<JobStore> store,
             JobQueueConfig config,
             ultrantor::EventLoop *loop);
    ~JobQueue();

    JobQueue(const JobQueue &) = delete;
    JobQueue &operator=(const JobQueue &) = delete;

    void registerHandler(std::string type, JobHandler handler);
    void start();
    void stop();
    bool running() const;
    Task<void> enqueue(Job job);

    uint64_t enqueuedCount() const;
    uint64_t completedCount() const;
    uint64_t failedCount() const;
    uint64_t deadLetteredCount() const;

  private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

using JobQueuePtr = std::shared_ptr<JobQueue>;

#endif

}
}
