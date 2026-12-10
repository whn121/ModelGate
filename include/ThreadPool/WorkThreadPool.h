#pragma once
#include "TaskQueue.h"
#include <atomic>
#include <functional>
#include <thread>
#include <vector>

// 业务线程池：执行具体的业务逻辑
class WorkThreadPool
{
  public:
    WorkThreadPool(int num = 4, std::size_t capacity = 128);
    inline static std::atomic<long long> queued{0}, rejected{0}, active{0}, wait_us{0}, started{0},
        expired{0};
    ~WorkThreadPool();
    // 提交任务。
    // Success：任务已转交给队列。
    // Full / Stopped：拒绝任务，不移动 task，也不调用 task.onComplete_()。
    TaskQueue::PushResult submit(Task &&task);
    void stop();

  private:
    void reaper();
    static void expireTask(Task &);
    void worker(); // 工作线程主函数
    int num_;
    std::atomic<bool> stop_{false};
    TaskQueue queue_;
    std::vector<std::thread> threads_;
    std::thread reaper_;
    std::mutex reap_mutex_;
    std::condition_variable reap_cv_;
};