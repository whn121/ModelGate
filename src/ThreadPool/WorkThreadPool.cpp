#include "ThreadPool/WorkThreadPool.h"
#include "Logger/AsyncLogger.h"

#include <sstream>
#include <utility>

WorkThreadPool::WorkThreadPool(int num, std::size_t capacity, std::string name,
                               std::shared_ptr<TaskQueue::Budget> budget)
    : name_(std::move(name)), num_(num > 0 ? num : 4), queue_(capacity, std::move(budget))
{
    try
    {
        reaper_ = std::thread([this] { reaper(); });
        for (int i = 0; i < num_; ++i)
            threads_.emplace_back([this] { worker(); });
    }
    catch (...)
    {
        stop();
        throw;
    }
}

WorkThreadPool::~WorkThreadPool()
{
    stop();
}

TaskQueue::PushResult WorkThreadPool::submit(Task &&task)
{
    task.queued_at = std::chrono::steady_clock::now();
    queued.fetch_add(1);
    const auto result = queue_.tryPush(std::move(task));

    if (result == TaskQueue::PushResult::Success)
        return result;
    queued.fetch_sub(1);
    rejected.fetch_add(1);
    ++rejected_;
    if (result == TaskQueue::PushResult::Full)
    {
        LOG_WARN("WorkThreadPool: rejected task because the queue is full");
    }
    else
    {
        LOG_WARN("WorkThreadPool: rejected task because the queue is stopped");
    }

    // 拒绝任务由调用方负责后续处理。
    // 不执行 run_，也不调用 onComplete_，避免将拒绝误判为正常完成。
    return result;
}

void WorkThreadPool::worker()
{
    while (true)
    {
        Task task = queue_.pop(); // 阻塞获取任务

        if (!task.run_)
        {
            // pop() 返回空 Task = 队列空 + 已停止
            // 说明所有任务都处理完了，可以退出
            break;
        }

        queued.fetch_sub(1);
        if (task.deadline <= std::chrono::steady_clock::now())
        {
            expireTask(task);
            continue;
        }
        active.fetch_add(1);
        ++active_;
        ++started_;
        const auto begin = std::chrono::steady_clock::now();
        wait_time_.Observe(std::chrono::duration<double>(begin - task.queued_at).count());
        started.fetch_add(1);
        wait_us.fetch_add(std::chrono::duration_cast<std::chrono::microseconds>(
                              std::chrono::steady_clock::now() - task.enqueued)
                              .count());
        // 关键：包 try-catch，防止业务抛异常把工作线程弄死
        try
        {
            task.run_();
        }
        catch (const std::exception &e)
        {
            LOG_ERROR("WorkThreadPool: task.run_ threw: " + std::string(e.what()));
        }
        catch (...)
        {
            LOG_ERROR("WorkThreadPool: task.run_ threw unknown exception");
        }

        execution_time_.Observe(
            std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count());
        --active_;
        active.fetch_sub(1);
        // onComplete_ 也要保护
        // 否则 FIFO 链条会断，后续 task 永远不执行
        if (task.onComplete_)
        {
            try
            {
                task.onComplete_();
            }
            catch (const std::exception &e)
            {
                LOG_ERROR("WorkThreadPool: task.onComplete_ threw: " + std::string(e.what()));
            }
            catch (...)
            {
                LOG_ERROR("WorkThreadPool: task.onComplete_ threw unknown exception");
            }
        }
    }
}

void WorkThreadPool::stop()
{
    bool expected = false;
    if (!stop_.compare_exchange_strong(expected, true))
        return;

    reap_cv_.notify_all();
    if (reaper_.joinable())
        reaper_.join();
    queue_.stop(); // 唤醒所有等待线程

    for (auto &t : threads_)
        if (t.joinable())
            t.join();
}
void WorkThreadPool::expireTask(Task &task)
{
    ++expired;
    ++expired_;
    try
    {
        if (task.onExpire_)
            task.onExpire_();
    }
    catch (...)
    {
        LOG_ERROR("Task expiry callback failed");
    }
    try
    {
        if (task.onComplete_)
            task.onComplete_();
    }
    catch (...)
    {
        LOG_ERROR("Task expiry completion failed");
    }
}
void WorkThreadPool::reaper()
{
    while (!stop_)
    {
        auto tasks = queue_.expired(std::chrono::steady_clock::now());
        queued.fetch_sub(tasks.size());
        for (auto &task : tasks)
            expireTask(task);
        std::unique_lock<std::mutex> g(reap_mutex_);
        reap_cv_.wait_for(g, std::chrono::milliseconds(10), [this] { return stop_.load(); });
    }
}

std::string WorkThreadPool::metricsText() const
{
    const auto queue = queue_.statistics();
    // Names are constructor-owned constants (work/control/stream), never request labels.
    const auto label = "pool=\"" + name_ + "\"";
    std::ostringstream out;
    out << "modelgate_pool_queued{" << label << "} " << queue.queued << "\nmodelgate_pool_capacity{" << label
        << "} " << queue.capacity << "\nmodelgate_pool_queue_peak{" << label << "} " << queue.peak
        << "\nmodelgate_pool_threads{" << label << "} " << num_ << "\nmodelgate_pool_active{" << label << "} "
        << active_ << "\nmodelgate_pool_rejected_total{" << label << "} " << rejected_
        << "\nmodelgate_pool_expired_total{" << label << "} " << expired_ << "\nmodelgate_pool_started_total{"
        << label << "} " << started_ << "\n";
    out << wait_time_.Text("modelgate_pool_wait_seconds", label)
        << execution_time_.Text("modelgate_pool_execution_seconds", label);
    return out.str();
}
