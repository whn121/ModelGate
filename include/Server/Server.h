#pragma once

#include "Reactor/Acceptor.h"
#include "Reactor/EventLoop.h"
#include "ThreadPool/IoThreadPool.h"
#include "ThreadPool/WorkThreadPool.h"
#include "Net/Socket.h"

#include <memory>
#include <functional>
#include <atomic>


// 服务器主类，组装所有组件
class Server 
{
public:
    explicit Server(std::shared_ptr<TaskQueue::Budget> budget = {});
    ~Server();
    bool start();   // 启动服务
    void stop(); // 停止服务
    std::string poolMetricsText() const { return workpool_.metricsText() + controlpool_.metricsText(); }
    void setcreator (std::function<std::shared_ptr<Connection> (int afd, EventLoop* loop)>); //设置对调为了解耦传给io

    void setDrainHandler(std::function<void()> h) { drainHandler_=std::move(h); }
    void setShutdownHandler(std::function<void()> h) { shutdownHandler_=std::move(h); }
    void setBusinessHandler(IoThreadPool::BusinessHandler handler);

private:
    std::function<void()> shutdownHandler_,drainHandler_;
    Socket listen_socket_;               // 监听套接字
    EventLoop mainloop_;                 // 主事件循环
    std::unique_ptr<Acceptor> acceptor_; // 接受器
    IoThreadPool iopool_;                // IO线程池
    WorkThreadPool controlpool_;
    WorkThreadPool workpool_;            // 业务线程池
    std::function<std::shared_ptr<Connection> (int afd, EventLoop* loop)> creator_;
    IoThreadPool::BusinessHandler businessHandler_;
    // 防止 Server::stop() 被重复执行
    std::atomic<bool> stopStarted_{false};
    std::atomic<bool> started_{false};
};