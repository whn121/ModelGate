#include "ThreadPool/WorkThreadPool.h"
#include <cassert>
#include <cstdio>
#include <future>
#include <stdexcept>
#include <thread>
int main()
{
    WorkThreadPool pool(1, 2);
    std::promise<void> entered, release, expired, completed;
    auto wait = release.get_future().share();
    Task blocker;
    blocker.run_ = [&]
    {
        entered.set_value();
        wait.wait();
    };
    assert(pool.submit(std::move(blocker)) == TaskQueue::PushResult::Success);
    entered.get_future().wait();
    std::atomic<int> calls{0};
    Task overdue;
    overdue.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
    overdue.run_ = [&] { ++calls; };
    overdue.onExpire_ = [&] { expired.set_value(); };
    overdue.onComplete_ = [&] { completed.set_value(); };
    const auto deadline = overdue.deadline;
    assert(pool.submit(std::move(overdue)) == TaskQueue::PushResult::Success);
    Task filler;
    filler.deadline = deadline;
    filler.run_ = [&] { ++calls; };
    filler.onExpire_ = [] { throw std::runtime_error("expiry callback"); };
    filler.onComplete_ = [] { throw std::runtime_error("expiry completion"); };
    assert(pool.submit(std::move(filler)) == TaskQueue::PushResult::Success);
    Task rejected;
    rejected.run_ = [&] { ++calls; };
    assert(pool.submit(std::move(rejected)) == TaskQueue::PushResult::Full);
    assert(expired.get_future().wait_for(std::chrono::milliseconds(300)) == std::future_status::ready);
    completed.get_future().wait();
    assert(calls == 0);
    Task next;
    std::atomic<int> completed_calls{0};
    next.run_ = [&]
    {
        ++calls;
        throw std::runtime_error("task");
    };
    next.onComplete_ = [&]
    {
        ++completed_calls;
        throw std::runtime_error("completion");
    };
    assert(pool.submit(std::move(next)) == TaskQueue::PushResult::Success);
    release.set_value();
    pool.stop();
    assert(calls == 1);
    assert(completed_calls == 1);
    const auto first = pool.metricsText();
    assert(first.find("modelgate_pool_rejected_total{pool=\"unnamed\"} 1\n") != std::string::npos);
    assert(first.find("modelgate_pool_expired_total{pool=\"unnamed\"} 2\n") != std::string::npos);
    assert(first.find("modelgate_pool_queue_peak{pool=\"unnamed\"} 2\n") != std::string::npos);
    WorkThreadPool independent(1, 1, "independent");
    Task isolated;
    isolated.run_ = [] {};
    assert(independent.submit(std::move(isolated)) == TaskQueue::PushResult::Success);
    independent.stop();
    const auto second = independent.metricsText();
    assert(second.find("modelgate_pool_rejected_total{pool=\"independent\"} 0\n") != std::string::npos);
    assert(second.find("modelgate_pool_expired_total{pool=\"independent\"} 0\n") != std::string::npos);
    assert(second.find("modelgate_pool_started_total{pool=\"independent\"} 1\n") != std::string::npos);
    assert(second.find("modelgate_pool_execution_seconds_count{pool=\"independent\"} 1\n") !=
           std::string::npos);
    assert(second.find("modelgate_pool_active{pool=\"independent\"} 0\n") != std::string::npos);
    DurationMetric duration;
    duration.Observe(.001);
    duration.Observe(.002);
    const auto histogram = duration.Text("test_seconds");
    assert(histogram.find("test_seconds_bucket{le=\"0.001\"} 1\n") != std::string::npos);
    assert(histogram.find("test_seconds_bucket{le=\"+Inf\"} 2\n") != std::string::npos);
    assert(histogram.find("test_seconds_count 2\n") != std::string::npos);
    assert(histogram.find("test_seconds_sum 0.003\n") != std::string::npos);
    assert(WorkThreadPool::expired == 2);
    // Deferred rows have already claimed 68 of the work queue's 80 slots.
    auto budget = std::make_shared<TaskQueue::Budget>();
    budget->borrowed = 68;
    TaskQueue shared(80, budget);
    const auto now = std::chrono::steady_clock::now();
    for (int i = 0; i < 12; ++i)
    {
        Task item;
        item.run_ = [] {};
        if (i % 2)
            item.deadline = now;
        assert(shared.tryPush(std::move(item)) == TaskQueue::PushResult::Success);
    }
    assert(shared.tryPush(Task{}) == TaskQueue::PushResult::Full);
    assert(budget->queued == 12 && budget->peak == 80);
    assert(shared.expired(now).size() == 6 && budget->queued == 6);
    for (int i = 0; i < 6; ++i)
        assert(shared.pop().run_);
    assert(!budget->queued && budget->borrowed == 68);
    budget->borrowed = 0;
    for (int i = 0; i < 80; ++i)
        assert(shared.tryPush(Task{}) == TaskQueue::PushResult::Success);
    assert(shared.tryPush(Task{}) == TaskQueue::PushResult::Full);
    shared.stop();
    assert(shared.tryPush(Task{}) == TaskQueue::PushResult::Stopped);
    TaskQueue queue(1);
    Task occupied;
    occupied.run_ = [] {};
    queue.push(std::move(occupied));
    int accepted_completed = 0;
    auto accepted = queue.pop();
    accepted.onComplete_ = [&] { ++accepted_completed; };
    queue.push(std::move(accepted));
    assert(accepted_completed == 0);
    int rejected_completed = 0;
    Task refused;
    refused.run_ = [] {};
    refused.onComplete_ = [&] { ++rejected_completed; };
    queue.push(std::move(refused));
    assert(rejected_completed == 1);
    auto owned = queue.pop();
    assert(accepted_completed == 0);
    owned.run_();
    owned.onComplete_();
    assert(accepted_completed == 1);
    queue.stop();
    Task refused_after_stop;
    refused_after_stop.run_ = [] {};
    const auto caller = std::this_thread::get_id();
    refused_after_stop.onComplete_ = [&]
    {
        assert(std::this_thread::get_id() == caller);
        ++rejected_completed;
    };
    queue.push(std::move(refused_after_stop));
    assert(rejected_completed == 2);
    Task stopped;
    stopped.run_ = [] {};
    assert(queue.tryPush(std::move(stopped)) == TaskQueue::PushResult::Stopped);
    assert(stopped.run_);
    std::printf("Evidence: queue rejected=1, expired=%lld; independent pool started=1; histogram samples=2\n",
                WorkThreadPool::expired.load());
}
