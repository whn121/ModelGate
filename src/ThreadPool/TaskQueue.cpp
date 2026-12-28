#include "ThreadPool/TaskQueue.h"
void TaskQueue::push(Task task)
{
    const auto onRejected = task.onComplete_;
    const auto result = tryPush(std::move(task));
    if (result != PushResult::Success && onRejected)
        onRejected();
}
TaskQueue::PushResult TaskQueue::tryPush(Task &&task)
{
    {
        std::lock_guard<std::mutex> g(mutex_);
        if (stopped_)
            return PushResult::Stopped;
        if (queue_.size() >= max_size_)
            return PushResult::Full;
        std::unique_lock<std::mutex> lock;
        if (budget_)
        {
            lock = std::unique_lock<std::mutex>(budget_->mutex);
            if (queue_.size() + budget_->borrowed >= max_size_)
                return PushResult::Full;
        }
        queue_.push_back(std::move(task));
        if (budget_)
        {
            budget_->queued = queue_.size();
            budget_->peak = std::max(budget_->peak, budget_->queued + budget_->borrowed);
        }
        if (queue_.size() > peak_)
            peak_ = queue_.size();
    }
    cv_.notify_one();
    return PushResult::Success;
}
Task TaskQueue::pop()
{
    std::unique_lock<std::mutex> g(mutex_);
    cv_.wait(g, [this] { return stopped_ || !queue_.empty(); });
    if (queue_.empty())
        return {};
    auto task = std::move(queue_.front());
    queue_.pop_front();
    if (budget_)
    {
        std::lock_guard<std::mutex> lock(budget_->mutex);
        budget_->queued = queue_.size();
    }
    return task;
}
std::vector<Task> TaskQueue::expired(std::chrono::steady_clock::time_point now)
{
    std::vector<Task> result;
    std::lock_guard<std::mutex> g(mutex_);
    for (auto it = queue_.begin(); it != queue_.end();)
        if (it->deadline <= now)
        {
            result.push_back(std::move(*it));
            it = queue_.erase(it);
            if (budget_)
            {
                std::lock_guard<std::mutex> lock(budget_->mutex);
                budget_->queued = queue_.size();
            }
        }
        else
            ++it;
    return result;
}
void TaskQueue::stop()
{
    {
        std::lock_guard<std::mutex> g(mutex_);
        stopped_ = true;
    }
    cv_.notify_all();
}

TaskQueue::Statistics TaskQueue::statistics() const
{
    std::lock_guard<std::mutex> g(mutex_);
    return {queue_.size(), max_size_, peak_};
}
