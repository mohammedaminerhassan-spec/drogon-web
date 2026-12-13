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
#include <trantor/net/EventLoop.h>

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
    std::vector<Job> deadLetters() const;
    size_t readyCount() const;
    size_t inflightCount() const;

  private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};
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

  private:
    struct TypeKeys
    {
        std::string scheduled;
        std::string inflight;
        std::string dead;
    };
    const TypeKeys &keysFor(const std::string &type);
    Task<void> reapType(const std::string &type, int64_t nowMs);

    nosql::RedisClientPtr client_;
    std::string keyPrefix_;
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
             trantor::EventLoop *loop);
    ~JobQueue();

    JobQueue(const JobQueue &) = delete;
    JobQueue &operator=(const JobQueue &) = delete;

    void registerHandler(std::string type, JobHandler handler);
    void start();
    void stop();
    bool running() const
    {
        return running_.load(std::memory_order_relaxed);
    }
    Task<void> enqueue(Job job);

    uint64_t enqueuedCount() const
    {
        return enqueued_.load(std::memory_order_relaxed);
    }
    uint64_t completedCount() const
    {
        return completed_.load(std::memory_order_relaxed);
    }
    uint64_t failedCount() const
    {
        return failed_.load(std::memory_order_relaxed);
    }
    uint64_t deadLetteredCount() const
    {
        return deadLettered_.load(std::memory_order_relaxed);
    }

  private:
    Task<void> runWorker();
    Task<void> processJob(Job &job);
    Task<void> failJob(Job &job, std::string reason);
    Task<void> deadLetterJob(Job &job, const std::string &reason);
    std::chrono::milliseconds backoffDelay(int attempts);

    std::shared_ptr<JobStore> store_;
    JobQueueConfig config_;
    trantor::EventLoop *loop_{nullptr};
    std::vector<std::string> claimTypes_;

    using Registry =
        std::unordered_map<std::string, JobHandler, std::hash<std::string>,
                           std::equal_to<std::string>>;
    mutable std::mutex registryMutex_;
    std::atomic<std::shared_ptr<const Registry>> registry_{
        std::make_shared<const Registry>()};
    std::mt19937_64 jitterRng_;
    std::atomic<bool> running_{false};
    alignas(64) std::atomic<bool> stopping_{false};
    alignas(64) std::atomic<uint64_t> enqueued_{0};
    alignas(64) std::atomic<uint64_t> completed_{0};
    alignas(64) std::atomic<uint64_t> failed_{0};
    alignas(64) std::atomic<uint64_t> deadLettered_{0};
};

using JobQueuePtr = std::shared_ptr<JobQueue>;

#endif

}
}
