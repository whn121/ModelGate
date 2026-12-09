#include "Server/Server.h"
#include "Logger/AsyncLogger.h"
#include "Common/Config.h"
#include "Common/SignalHandler.h"

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <cstring>
#include <utility>


namespace
{
    bool resolve_ipv4(const std::string& host, uint32_t& address)
    {
        in_addr parsed{};
        if (::inet_pton(AF_INET, host.c_str(), &parsed) == 1)
        {
            address = ntohl(parsed.s_addr);
            return true;
        }

        addrinfo hints{};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        addrinfo* result = nullptr;
        if (::getaddrinfo(host.c_str(), nullptr, &hints, &result) != 0)
            return false;

        bool found = false;
        for (addrinfo* it = result; it != nullptr; it = it->ai_next)
        {
            if (it->ai_family != AF_INET || it->ai_addr == nullptr) continue;
            const auto* addr = reinterpret_cast<const sockaddr_in*>(it->ai_addr);
            address = ntohl(addr->sin_addr.s_addr);
            found = true;
            break;
        }
        ::freeaddrinfo(result);
        return found;
    }
}

Server::Server()
    : iopool_(Config::instance().io_threads),
    workpool_(Config::instance().work_threads) {}

Server::~Server()
{
    stop();
}

bool Server::start() 
{
    if (stopStarted_ || started_.exchange(true)) return false;
    if (!creator_) { LOG_ERROR("Connection factory is not configured"); return false; }
    //为了解耦吧函数传给iopt
    if (creator_) iopool_.setbuildconn (creator_);
    // 创建监听socket
    if (!listen_socket_.m_init(IP::ipv4, Proto::tcp)) 
    {
        LOG_INFO("socket创建失败"); return false;
    }
    listen_socket_.setReuseAddr(true);

    uint16_t port = Config::instance().port;

    // A malformed bind host must fail closed. Never silently widen to 0.0.0.0.
    uint32_t bind_addr = INADDR_ANY;
    const std::string host = Config::instance().bind_host;
    if (!host.empty() && !resolve_ipv4(host, bind_addr))
    {
        LOG_ERROR("bind-host 无法解析，拒绝启动: " + host);
        listen_socket_.close();
        return false;
    }
    if (!listen_socket_.m_bind(port, bind_addr)) { LOG_INFO("绑定失败"); return false; }
    if (!listen_socket_.m_listen())   { LOG_INFO("监听失败"); return false; }

    LOG_INFO("监听成功，端口: " + std::to_string(port));

    // 创建Acceptor，设置新连接回调
    acceptor_ = std::make_unique<Acceptor>(listen_socket_.getFd(), &mainloop_);
    acceptor_->setCallBack([this](int afd) { iopool_.submit(afd); });
    acceptor_->listen();

    // 设置IO线程池的工作回调：将Task投递给业务线程池
    iopool_.setCallBack([this](Task&& task) { return workpool_.submit(std::move(task)); });
    
    // 转发业务处理器给 IoThreadPool
    if (businessHandler_) iopool_.setBusinessHandler(businessHandler_);
    if (closeCallback_)   iopool_.setCloseCallback(closeCallback_);

    // 注册信号处理：收到SIGINT/SIGTERM时停止主循环
    SignalHandler::init(mainloop_.wakeupFd());

    // 启动主事件循环（阻塞）
    mainloop_.loop();

    LOG_INFO("主循环退出，开始关闭...");
    return true;
}



void Server::stop()
{
    bool expected = false;

    // 整个停服流程只允许一个调用者执行。
    if (!stopStarted_.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
    {
        return;
    }

    // 1. 确保主事件循环停止。
    // 当前正常调用路径是 start() 已经返回。
    mainloop_.assertInLoopThread();
    mainloop_.stop();
   
    // 2. 注销监听Channel, 再注销Acceptor
    if (acceptor_)
    {
        acceptor_->stop();
        acceptor_.reset();
    }

    // 3. 释放监听socket
    listen_socket_.close();

    // 4.排空已提交的业务任务
    workpool_.stop();

    // 4.5 主 EventLoop 已在 start() 返回前被 SignalHandler 停止，
    // onTaskComplete 里的 runInLoop 全部失败。此时 workpool_ 已排空，
    // taskRunning_ 全部为 false，在主线程直接认领 pending 关闭。
    mainloop_.drainClosingConnections();

    // 5. 排空 RuntimeEngine，期间 IO 线程仍可处理完成回调和响应
    if (beforeIoShutdownCallback_)
    {
        beforeIoShutdownCallback_();
    }

    // 6. 在io循环运行时, 让现有连接进入关闭流程
    LOG_INFO("Server stopping: closing all connections");
    iopool_.closeAllConnections();

    // 7. 业务任务排空后，再关闭主 EventLoop 管理的连接。
    mainloop_.closeAllConnections();

    // 8. 等待业务任务产生的io收尾回调完成
    LOG_INFO("Server stopping: draining I/O callbacks");
    iopool_.waitForPendingCallbacks();

    // 9. 最后停止并join io 线程池
    iopool_.stop();

    LOG_INFO("Server stopped");
}



void Server::setcreator (std::function<std::shared_ptr<Connection> (int afd, EventLoop* loop)> creator)
{
    creator_ = creator;
}

void Server::setBusinessHandler(IoThreadPool::BusinessHandler handler)
{
    businessHandler_ = std::move(handler);
}

void Server::setCloseCallback(std::function<void(int)> cb)
{
    closeCallback_ = std::move(cb);
}

void Server::setBeforeIoShutdownCallback(std::function<void()> cb)
{
    beforeIoShutdownCallback_ = std::move(cb);
}

TaskQueue::PushResult Server::submitWork(Task&& task)
{
    return workpool_.submit(std::move(task));
}