#pragma once

#include "Reactor/EventLoop.h"
#include "ThreadPool/Task.h"
#include "ThreadPool/TaskQueue.h"
#include <any>
#include <atomic>
#include <functional>
#include <memory>
#include <thread>
#include <vector>

// IO线程池：管理一组子EventLoop，每个事件循环运行在独立线程
class IoThreadPool
{
  public:
    IoThreadPool(int num = 4);
    ~IoThreadPool();
    void submit(int afd);                                               // 分发新连接
    void setCallBack(std::function<TaskQueue::PushResult(Task &&)> cb); // 设置工作线程池回调
    void stop();

    // 在所有 I/O 循环中发起现有连接的关闭流程，并等待关闭请求执行。
    void closeAllConnections();

    // 等待各 I/O 循环执行调用前已排队的回调。
    // 应在 WorkThreadPool 停止并 join 后调用。
    void waitForPendingCallbacks();

    void setbuildconn(std::function<std::shared_ptr<Connection>(int afd, EventLoop *loop)>);

    using BusinessHandler = std::function<void(std::shared_ptr<Connection>, const std::any &)>;

    void setBusinessHandler(BusinessHandler handler);

  private:
    void worker(int idx);                           // 线程工作函数
    std::vector<std::unique_ptr<EventLoop>> loops_; // 子EventLoop
    std::vector<std::thread> threads_;
    std::atomic<bool> stop_{false};
    int num_;
    std::function<TaskQueue::PushResult(Task &&)> workCallback_; // 投递给工作线程池
    std::atomic<size_t> next_{0};                                // 轮询计数器
    size_t max_connections_{0};                                  // 0 = 不限
    std::atomic<size_t> active_connections_{0};

    // 由 Server 注入连接工厂和业务入口，IO 层不依赖具体协议。
    std::function<std::shared_ptr<Connection>(int afd, EventLoop *loop)> buildconn_;

    BusinessHandler businessHandler_;
};