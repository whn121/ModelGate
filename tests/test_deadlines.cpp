#include "ThreadPool/WorkThreadPool.h"
#include <cassert>
#include <future>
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
    assert(pool.submit(std::move(filler)) == TaskQueue::PushResult::Success);
    Task rejected;
    rejected.run_ = [&] { ++calls; };
    assert(pool.submit(std::move(rejected)) == TaskQueue::PushResult::Full);
    assert(expired.get_future().wait_for(std::chrono::milliseconds(300)) == std::future_status::ready);
    completed.get_future().wait();
    assert(calls == 0);
    Task next;
    next.run_ = [&] { ++calls; };
    assert(pool.submit(std::move(next)) == TaskQueue::PushResult::Success);
    release.set_value();
    pool.stop();
    assert(calls == 1);
    assert(WorkThreadPool::expired == 2);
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
}
