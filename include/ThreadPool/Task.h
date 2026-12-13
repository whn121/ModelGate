#pragma once
#include <any>
#include <chrono>
#include <functional>

// 任务结构体，在工作线程池中传递
struct Task
{
    // 回调的捕获决定资源寿命：连接调度使用 weak_ptr，业务 Sink 可显式持有连接。
    // 任务入池后，Worker 或过期清理线程负责调用完成回调；提交失败由调用方处理。
    std::chrono::steady_clock::time_point enqueued = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max();
    // Set by the owning pool on submission; distinct from request receive/deadline origin.
    std::chrono::steady_clock::time_point queued_at;
    std::function<void()> onExpire_;
    bool control = false;
    std::any message_;          // 解析后的请求消息
    std::function<void()> run_; // 真正执行的业务逻辑

    // 完成后归还连接的调度槽位。
    std::function<void()> onComplete_;
};
