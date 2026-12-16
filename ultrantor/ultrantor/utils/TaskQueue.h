#pragma once

#include "NonCopyable.h"
#include <atomic>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
namespace ultrantor
{
// Thrown to the caller of TaskQueue::syncTaskInQueue() when the queue
// is stopped before the submitted task could run. Previously such a
// call blocked forever: the stopped queue's workers exited, the queued
// task was dropped, and the completion promise was never set. The wait
// now fails fast instead. Queues that run every submitted task never
// raise this.
class TaskQueueStoppedError : public std::exception
{
  public:
    const char *what() const noexcept override
    {
        return "task queue stopped before the synchronous task could run";
    }
};
class TaskQueue : public NonCopyable
{
  public:
    virtual void runTaskInQueue(const std::function<void()> &task) = 0;
    virtual void runTaskInQueue(std::function<void()> &&task) = 0;
    virtual std::string getName() const
    {
        return "";
    };
    // True once the queue has been stopped and will no longer run
    // queued tasks. syncTaskInQueue() consults this after submitting,
    // so a queue stopped concurrently with the submission fails the
    // wait instead of hanging on a task that can never run. Queues
    // that cannot be stopped keep the default false.
    virtual bool isStopped() const
    {
        return false;
    }
    void syncTaskInQueue(const std::function<void()> &task)
    {
        // The completion promise lives in shared state tracked by the
        // queue so that it is fulfilled exactly once: by the task
        // running (fulfilSyncTaskState_) or by the queue's stop path
        // failing it (failSyncTaskState_) when the task is dropped.
        // The state is registered before the task is submitted and
        // dropped after the wait ends (scope-exit guarantee in the
        // catch below), so a stopped queue can always find and fail
        // every pending synchronous submission.
        auto state = std::make_shared<SyncTaskState>();
        {
            std::lock_guard<std::mutex> lock(syncMutex_);
            outstandingSyncTasks_.push_back(state);
        }
        std::future<void> fut = state->promise.get_future();
        try
        {
            runTaskInQueue([state, task]() {
                task();
                fulfilSyncTaskState_(state);
            });
            if (isStopped())
            {
                // Stopped concurrently with the submission: the task
                // may never run. The done-exchange in
                // failSyncTaskState_ makes this a no-op when the task
                // already fulfilled the promise.
                failSyncTaskState_(state);
            }
            fut.get();
        }
        catch (...)
        {
            // Scope-exit guarantee: never leave the tracking entry
            // behind, whether the submission itself threw or the wait
            // was failed by the stop path (TaskQueueStoppedError).
            forgetSyncTaskState_(state);
            throw;
        }
        forgetSyncTaskState_(state);
    };
    virtual ~TaskQueue()
    {
    }

  protected:
    struct SyncTaskState
    {
        std::promise<void> promise;
        std::atomic_bool done{false};
    };
    // Fulfillment helpers; exactly-once via the done exchange. The
    // queue's stop path fails every tracked state once its workers
    // have exited, so no syncTaskInQueue() waiter can outlive a
    // stopped queue.
    static void fulfilSyncTaskState_(const std::shared_ptr<SyncTaskState> &state)
    {
        bool expected = false;
        if (state->done.compare_exchange_strong(expected, true))
        {
            state->promise.set_value();
        }
    }
    static void failSyncTaskState_(const std::shared_ptr<SyncTaskState> &state)
    {
        bool expected = false;
        if (state->done.compare_exchange_strong(expected, true))
        {
            state->promise.set_exception(
                std::make_exception_ptr(TaskQueueStoppedError{}));
        }
    }
    // Drops the tracking entry once the wait has ended (idempotent;
    // the stop path's fail pass is a no-op for forgotten states).
    void forgetSyncTaskState_(const std::shared_ptr<SyncTaskState> &state)
    {
        std::lock_guard<std::mutex> lock(syncMutex_);
        for (auto it = outstandingSyncTasks_.begin();
             it != outstandingSyncTasks_.end();
             ++it)
        {
            if (it->get() == state.get())
            {
                outstandingSyncTasks_.erase(it);
                return;
            }
        }
    }
    // Outstanding synchronous submissions, guarded by syncMutex_.
    // ConcurrentTaskQueue::stop() fails every entry here after its
    // workers have exited.
    std::mutex syncMutex_;
    std::vector<std::shared_ptr<SyncTaskState>> outstandingSyncTasks_;
};
}
