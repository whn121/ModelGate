#pragma once
#include "Task.h"
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
class TaskQueue
{
  public:
    enum class PushResult
    {
        Success,
        Stopped,
        Full
    };
    // The work FIFO and a deferred stage may share the same bounded backlog.
    // Lock order is queue then budget. Deferred admission only locks the budget.
    struct Budget
    {
        std::mutex mutex;
        std::size_t queued = 0, borrowed = 0, peak = 0;
    };
    explicit TaskQueue(std::size_t capacity = 4096, std::shared_ptr<Budget> budget = {})
        : max_size_(capacity ? capacity : 4096), budget_(std::move(budget)) {}
    void push(Task);
    // Success transfers the task to the queue; rejection leaves ownership with the caller.
    PushResult tryPush(Task &&);
    Task pop();
    std::vector<Task> expired(std::chrono::steady_clock::time_point);
    void stop();
    struct Statistics
    {
        std::size_t queued, capacity, peak;
    };
    Statistics statistics() const;

  private:
    std::deque<Task> queue_;
    mutable std::mutex mutex_;
    std::size_t peak_ = 0;
    std::condition_variable cv_;
    bool stopped_ = false;
    const std::size_t max_size_;
    const std::shared_ptr<Budget> budget_;
};
