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
    virtual bool isStopped() const
    {
        return false;
    }
    void syncTaskInQueue(const std::function<void()> &task)
    {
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
                failSyncTaskState_(state);
            }
            fut.get();
        }
        catch (...)
        {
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
    std::mutex syncMutex_;
    std::vector<std::shared_ptr<SyncTaskState>> outstandingSyncTasks_;
};
}
