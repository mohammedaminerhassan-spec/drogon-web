#pragma once

#include <ultrantor/net/EventLoop.h>
#include <ultrantor/utils/Logger.h>
#include <ultrantor/exports.h>
#include <map>
#include <memory>
#include <mutex>
#include <deque>
#include <vector>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <atomic>
#include <assert.h>

#define TIMING_BUCKET_NUM_PER_WHEEL 100
#define TIMING_TICK_INTERVAL 1.0

namespace ultrantor
{
using EntryPtr = std::shared_ptr<void>;

using EntryBucket = std::unordered_set<EntryPtr>;
using BucketQueue = std::deque<EntryBucket>;
class ULTRANTOR_EXPORT TimingWheel
{
  public:
    class CallbackEntry
    {
      public:
        CallbackEntry(std::function<void()> cb) : cb_(std::move(cb))
        {
        }
        ~CallbackEntry()
        {
            cb_();
        }

      private:
        std::function<void()> cb_;
    };
    TimingWheel(ultrantor::EventLoop *loop,
                size_t maxTimeout,
                float ticksInterval = TIMING_TICK_INTERVAL,
                size_t bucketsNumPerWheel = TIMING_BUCKET_NUM_PER_WHEEL);

    void insertEntry(size_t delay, EntryPtr entryPtr);

    void insertEntryInloop(size_t delay, EntryPtr entryPtr);

    EventLoop *getLoop()
    {
        return loop_;
    }

    ~TimingWheel();

  private:
    std::vector<BucketQueue> wheels_;

    std::atomic<size_t> ticksCounter_{0};

    // Shared liveness flag. Off-loop insertEntry() calls marshal through
    // runInLoop with a *copy* of this flag, so a lambda queued shortly
    // before destruction becomes a no-op instead of touching a destroyed
    // wheel. Set to false at the top of ~TimingWheel (loop thread).
    std::shared_ptr<std::atomic<bool>> alive_{
        std::make_shared<std::atomic<bool>>(true)};

    ultrantor::TimerId timerId_;
    ultrantor::EventLoop *loop_;

    float ticksInterval_;
    size_t wheelsNum_;
    size_t bucketsNumPerWheel_;
};
}
