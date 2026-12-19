#include "Reactor/EventLoop.h"
#include "Net/Connection.h"
#include <sys/eventfd.h>
#include <unistd.h>
#include "Logger/AsyncLogger.h"
#include <sys/timerfd.h>
#include "Common/SignalHandler.h"
#include <stdexcept>
#include <system_error>
#include <cstring>



EventLoop::EventLoop() : owner_thread_id_ (std::this_thread::get_id())
{
    events_.resize(1024);
    efd_ = epoll_create1(EPOLL_CLOEXEC);  // 创建epoll实例
    wakeup_fd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC); // 创建eventfd

    // 将wakeup_fd_注册到epoll，监听读事件
    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.fd = wakeup_fd_;
    if (efd_ < 0 || wakeup_fd_ < 0 || epoll_ctl(efd_, EPOLL_CTL_ADD, wakeup_fd_, &ev) < 0) {
        const int error = errno;
        if (wakeup_fd_ >= 0) ::close(wakeup_fd_);
        if (efd_ >= 0) ::close(efd_);
        throw std::runtime_error("EventLoop initialization failed: " + std::string(strerror(error)));
    }

    // 每 100ms 检查接收/响应截止，以及 60 秒空闲上限
    try
    {
        setTimer(100, [this] { checkIdleConnections(60); });
    }
    catch (...)
    {
        // A throwing constructor will not run ~EventLoop().
        if (timerfd_ >= 0)
            ::close(timerfd_);
        ::close(wakeup_fd_);
        ::close(efd_);
        throw;
    }
}

EventLoop::~EventLoop()
{
    SignalHandler::reset(wakeup_fd_);
    // timerChannel_ 的注销依赖 efd_，
    // 所以必须在关闭 efd_ 之前执行。
    if (timerChannel_)
    {
        // 只有在Eventloop所属线程中, 才调用带线程断言的接口
        if (isInLoopThread())
        {
            removeChannel(timerChannel_.get());
        }
        else
        {
            // 这里仅允许再Eventloop已经停止且所属线程已经退出后执行
            // 此时不会再有其他线程访问channels_
            if (efd_ != -1 && timerfd_ != -1)
            {
                if (::epoll_ctl(efd_, EPOLL_CTL_DEL, timerfd_, nullptr) < 0 && errno != ENOENT && errno != EBADF)
                {
                    LOG_WARN("EventLoop destructor: timerfd epoll DEL failed: " + std::string(strerror(errno)));
                }
            }

            timerChannel_->setEvents(0);
            channels_.erase(timerChannel_->getFd());
        }

        timerChannel_.reset();
    }

    // timerChannel 已经从 epoll 中移除，
    // 现在可以关闭 timerfd。
    if (timerfd_ != -1)
    {
        ::close(timerfd_);
        timerfd_ = -1;
    }

    // wakeup_fd_ 已经不再需要。
    if (wakeup_fd_ != -1)
    {
        ::close(wakeup_fd_);
        wakeup_fd_ = -1;
    }

    // 最后关闭 epoll 实例。
    if (efd_ != -1)
    {
        ::close(efd_);
        efd_ = -1;
    }
}

void EventLoop::loop()
{
    owner_thread_id_ = std::this_thread::get_id();   // 记录实际运行 loop 的线程

    {
        std::lock_guard<std::mutex> lock(start_mtx_);
        started_ = true;
    }
    start_cv_.notify_all();

    // 上一轮待销毁的连接，放在这里析构
    // 避免 pendingConnections_.clear() 一次性析构所有 shared_ptr 造成 IO 线程卡顿
    std::vector<std::shared_ptr<Connection>> garbage;

    while (!stop_)
    {
        // 上一轮的 garbage 在这里析构
        garbage.clear();

        // 阻塞等待事件，-1表示无限等待
        int n = epoll_wait(efd_, events_.data(), events_.size(), -1);
        if (n < 0)
        {
            if (errno == EINTR)
            {
                continue;  // 被信号中断，继续等待
            }
            LOG_ERROR("epoll_wait failed: " + std::string(strerror(errno)));
            break;
        }

        // 关键：如果事件数达到上限，下次扩容
        // 防止 events_ 固定 1024 导致高并发时每次唤醒只处理 1024 个事件
        if (static_cast<size_t>(n) == events_.size() && events_.size() < 65536)
        {
            events_.resize(events_.size() * 2);
            LOG_INFO("EventLoop events_ resized to " + std::to_string(events_.size()));
        }

        for (int i = 0; i < n; ++i)
        {
            int fd = static_cast<int>(events_[i].data.u64 & 0xffffffffULL);
            if (fd == wakeup_fd_)
            {
                // 唤醒事件：读出数据清空计数器，然后执行投递的任务
                uint64_t dummy = 0;
                // eventfd 读失败（EAGAIN / EINTR）不影响后面取任务，显式忽略返回值
                const ssize_t nread = ::read(wakeup_fd_, &dummy, sizeof(dummy));
                (void)nread;
                std::vector<std::function<void()>> tasks;
                {
                    std::lock_guard<std::mutex> lock(mtx_);
                    tasks.swap(task_queue_);
                }
                for (auto& task : tasks) 
                {
                    try { task(); }
                    catch (const std::exception& e) { LOG_ERROR("EventLoop callback failed: " + std::string(e.what())); }
                    catch (...) { LOG_ERROR("EventLoop callback failed"); }
                }
                if (SignalHandler::requested(wakeup_fd_)) stop();
            }
            else
            {
                auto gen=generations_.find(fd);
                if(gen==generations_.end() || gen->second!=static_cast<uint32_t>(events_[i].data.u64>>32)) continue;
                auto it = channels_.find(fd);
                if (it != channels_.end())
                {
                    Channel* ch = it -> second;

                    // 一个连接的回调抛异常不能拖垮整个 loop。
                    // 捕获后走这个连接自己的关闭流程, 其他连接照常处理。
                    try
                    {
                        ch->handleEvent(events_[i].events); // 执行回调
                    }
                    catch(const std::exception& e)
                    {
                        LOG_ERROR("EventLoop: handleEvent threw on fd=" + std::to_string(fd)
                             + ": " + e.what() + ", closing connection");
                        auto connIt = connections_.find(fd);
                        if (connIt != connections_.end() && connIt->second)
                        {
                            connIt->second->close();
                        }
                    }
                    catch(...)
                    {
                        LOG_ERROR("EventLoop: handleEvent threw unknown exception on fd="
                            + std::to_string(fd) + ", closing connection");
                        auto connIt = connections_.find(fd);
                        if (connIt != connections_.end() && connIt->second)
                        {
                            connIt->second->close();
                        }
                    }
                }
            }
        }

        // swap 到局部变量，下一轮开头统一析构，避开当前事件回调栈
        garbage.swap(pendingConnections_);
    }
    // Stop closes cross-thread admission under mtx_; execute all previously admitted callbacks.
    std::vector<std::function<void()>> remaining;
    {
        std::lock_guard<std::mutex> lock(mtx_);
        stop_ = true;
        remaining.swap(task_queue_);
    }
    for (auto& task : remaining) 
    {
        try { task(); }
        catch (const std::exception& e) { LOG_ERROR("EventLoop drain failed: " + std::string(e.what())); }
        catch (...) { LOG_ERROR("EventLoop drain failed"); }
    }

    // Loop 即将退出。执行一次强制关闭兜底：
    // 所有仍挂在 connections_ 上的连接，无论处于 Connected 还是 Closing，
    // 都必须在 loop 线程内完成最终清理，否则 fd 永远不会被关闭。
    // 两轮扫描：第一轮强制进入 Closing 并尝试认领；
    // 第二轮覆盖"第一轮时 taskRunning_ == true、但任务已在本轮结束时完成"的连接。
    for (int round = 0; round < 2; ++round)
    {
        std::vector<std::shared_ptr<Connection>> snapshot;
        snapshot.reserve(connections_.size());

        for (const auto& [fd, conn] : connections_)
        {
            if (conn) snapshot.push_back(conn);
        }

        if (snapshot.empty()) break;

        for (const auto& conn : snapshot)
        {
            if (!conn) continue;
            if (round == 0) conn->forceCloseOnLoopStop();
            else            conn->finalizeCloseIfPending();
        }
    }
}

bool EventLoop::runInLoop(std::function<void()> cb)
{
    if (isInLoopThread()) {
        cb();
        return true;
    }
    std::lock_guard<std::mutex> lock(mtx_);
    if (stop_) return false;
    task_queue_.emplace_back(std::move(cb));
    wakeUp();
    return true;
}

void EventLoop::wakeUp()
{
    const uint64_t one = 1;
    ssize_t result;
    do { result = ::write(wakeup_fd_, &one, sizeof(one)); }
    while (result < 0 && errno == EINTR);
    // EAGAIN means eventfd already contains a wakeup; producers must outlive neither loop nor fd.
}

void EventLoop::stop()
{
    std::lock_guard<std::mutex> lock(mtx_);
    stop_ = true;
    wakeUp();  // 唤醒，让循环退出
}

void EventLoop::updateChannel(Channel* ch, uint32_t events)
{
    assertInLoopThread();

    epoll_event ev{};
    // 始终监听 EPOLLRDHUP，对端关闭写端时能感知
    // 改了不是始终了为了添加半关闭继续解析,配合read()读到EOF不再关闭连接,不改就一直收到EPOLLRDHUP
    ev.events = events;

    if (events & EPOLLIN)
    {
        ev.events |= EPOLLRDHUP;
    }

    auto gen=++nextGeneration_; if(gen==0)gen=++nextGeneration_;
    ev.data.u64=(static_cast<uint64_t>(gen)<<32)|static_cast<uint32_t>(ch->getFd());

    int ret = epoll_ctl(efd_, EPOLL_CTL_ADD, ch->getFd(), &ev);
    if (ret < 0)
    {
        int saved_errno = errno;
        LOG_ERROR("epoll_ctl ADD failed, fd=" + std::to_string(ch->getFd())
                  + " errno=" + std::to_string(saved_errno)
                  + " (" + std::string(strerror(saved_errno)) + ")");
        return;
    }

    ch->setEvents(events);   // Channel 内部只记录调用者关心的事件
    channels_[ch->getFd()] = ch;
    generations_[ch->getFd()]=gen;
}

void EventLoop::removeChannel(Channel* ch)
{
    assertInLoopThread();   // 确保在所属线程

    int ret = epoll_ctl(efd_, EPOLL_CTL_DEL, ch->getFd(), nullptr);
    if (ret < 0)
    {
        int saved_errno = errno;
        std::string log_str = "epoll_ctl DEL failed, fd=" + std::to_string(ch->getFd())
        + " errno=" + std::to_string(saved_errno)
        + " (" + std::string(strerror(saved_errno)) + ")";
        LOG_ERROR(log_str);
    }
    ch -> setEvents (0); //清空内部状态
    channels_.erase(ch->getFd());
    generations_.erase(ch->getFd());
}

void EventLoop::updateConnection(std::shared_ptr<Connection> conn)
{
    assertInLoopThread();   // 确保在所属线程

    connections_[conn->getChannel()->getFd()] = conn;
}

void EventLoop::removeConnection(int fd)
{
    assertInLoopThread();   // 确保在所属线程

    // channel如果仍在channels_中, 说明他尚未被提前移除
    // 只有这种情况下才执行EPOLL_CTL_DEL
    auto channelIt = channels_.find (fd);

    if (channelIt != channels_.end ())
    {
        Channel* channel = channelIt->second;
        channel->setEvents(0);

        int ret = epoll_ctl(efd_, EPOLL_CTL_DEL, fd, nullptr);
        if (ret < 0)
        {
            int saved_errno = errno;
            LOG_ERROR("epoll_ctl DEL failed, fd=" + std::to_string(fd) + " errno=" + std::to_string(saved_errno)
                + " (" + std::string(strerror(saved_errno)) + ")");

        }

        channels_.erase(channelIt);
        generations_.erase(fd);
    }

    // 即使channel已经提前移除, 也不能漏掉Connection的最终清理
    // 移除 Connection 映射，但暂存 shared_ptr，延迟析构
    auto connIt = connections_.find (fd);

    if (connIt != connections_.end())
    {
        auto conn = connIt->second;

        // 真正关闭socket, 并将connection暂存到点前循环周期的末尾
        conn->finishClose();
        // 延迟析构, 避免事件回调执行期间销毁connection
        pendingConnections_.push_back(conn);

        connections_.erase(connIt);
    }
}


void EventLoop::closeAllConnections(std::function<void()> done)
{
    // 所有连接的关闭操作都必须在所属 EventLoop 线程执行。
    if (!runInLoop([this, done]() mutable
    {
        closingConnections_ = true;
        // 先保存快照：conn->close() 可能同步触发 removeConnection()，
        // 从而修改 connections_，因此不能在遍历原 map 时直接关闭。
        std::vector<std::shared_ptr<Connection>> snapshot;
        snapshot.reserve(connections_.size());

        for (const auto& [fd, conn] : connections_)
        {
            if (conn)
            {
                snapshot.push_back(conn);
            }
        }

        // 逐个发起关闭。
        // 若连接还有正在执行的业务任务，最终关闭会延迟到任务完成后。
        for (const auto& conn : snapshot)
        {
            conn->close();
        }

        // 这里只表示本轮关闭请求已发起，不代表所有 fd 已关闭。
        if (done)
        {
            done();
        }
    })) { if (done) done(); }
}

void EventLoop::drainClosingConnections()
{
    assertInLoopThread();

    // 先快照：finalizeCloseIfPending 会触发 removeConnection，
    // 进而修改 connections_，不能在遍历原 map 时直接调用。
    std::vector<std::shared_ptr<Connection>> snapshot;
    snapshot.reserve(connections_.size());

    for (const auto& [fd, conn] : connections_)
    {
        if (conn) snapshot.push_back(conn);
    }

    for (const auto& conn : snapshot)
    {
        if (conn) conn->finalizeCloseIfPending();
    }
}

void EventLoop::updateChannelEvent(Channel* ch, uint32_t events)
{
    assertInLoopThread();

    //这个优化有bug
    // 事件没变 → 跳过 epoll_ctl，减少系统调用
    //if (ch->getEvents() == events)
    //{
    //    return;
    //}

    epoll_event ev{};
    ev.events = events;

    if (events & EPOLLIN)
    {
        ev.events |= EPOLLRDHUP;
    }

    ev.data.u64=(static_cast<uint64_t>(generations_.at(ch->getFd()))<<32)|static_cast<uint32_t>(ch->getFd());

    int ret = epoll_ctl(efd_, EPOLL_CTL_MOD, ch->getFd(), &ev);
    if (ret < 0)
    {
        int saved_errno = errno;
        LOG_ERROR("epoll_ctl MOD failed, fd=" + std::to_string(ch->getFd())
                  + " errno=" + std::to_string(saved_errno)
                  + " (" + std::string(strerror(saved_errno)) + ")");
        return;
    }

    ch->setEvents(events);
}

void EventLoop::assertInLoopThread() const
{
    if (std::this_thread::get_id() != owner_thread_id_)
    {
        LOG_ERROR("EventLoop method called from wrong thread!");
        abort();   // 直接终止，因为继续执行会导致数据竞争
    }
}

void EventLoop::setTimer(int interval_ms, std::function<void()> cb)
{
    timerCallback_ = std::move(cb);

    //创建timerfd
    timerfd_ = ::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (timerfd_ < 0)
        throw std::system_error(errno, std::generic_category(), "timerfd_create");

    // 首次及后续触发均使用 interval_ms
    struct itimerspec its {};
    its.it_value.tv_sec = interval_ms / 1000;
    its.it_value.tv_nsec = (interval_ms % 1000) * 1000000L;
    its.it_interval = its.it_value;

    if (::timerfd_settime(timerfd_, 0, &its, nullptr) < 0)
        throw std::system_error(errno, std::generic_category(), "timerfd_settime");

    // 创建 Channel, 注册读事件
    timerChannel_ = std::make_unique<Channel> (timerfd_);
    timerChannel_->setreadCallBack ([this] { handleTimer(); });
    updateChannel (timerChannel_.get(), EPOLLIN);
    if (!(timerChannel_->getEvents() & EPOLLIN))
        throw std::runtime_error("EventLoop timer registration failed");

    LOG_INFO("Timer set to " + std::to_string(interval_ms) + "ms interval");
}

void EventLoop::handleTimer()
{
    // 必须读出到期次数，否则 timerfd 一直可读
    // 内核维护,要么读8字节,要不没读
    uint64_t expirations = 0;
    ssize_t n = ::read(timerfd_, &expirations, sizeof(expirations));
    if (n != sizeof(expirations))
    {
        LOG_WARN("timerfd read failed");
        return;
    }

    // 执行用户回调
    if (timerCallback_) {
        timerCallback_();
    }

}

void EventLoop::checkIdleConnections(int timeout_sec)
{
    assertInLoopThread();   // 只在所属线程执行

    std::vector<int> timeout_fds;
    timeout_fds.reserve(16);

    for (const auto& [fd, conn] : connections_)
    {
        if (conn->timedOut(std::chrono::steady_clock::now()) ||
            conn->idleSeconds() > timeout_sec)
        {
            timeout_fds.push_back(fd);
        }
    }

    if (timeout_fds.empty()) return;

    LOG_INFO("Timeout scan: " + std::to_string(timeout_fds.size())
             + " connections idle for more than "
             + std::to_string(timeout_sec) + "s");

    for (int fd : timeout_fds)
    {
        // 关键：不能直接 erase，要走统一关闭流程
        auto it = connections_.find(fd);
        if (it == connections_.end()) continue;

        auto conn = it->second;
        // handleClose 是幂等的，内部会触发 closeCallback
        // closeCallback 里会调 onConnectionClosed + removeConnection
        conn->close();   // 线程安全（内部 runInLoop）
    }
}

void EventLoop::waitUntilStarted()
{
    std::unique_lock<std::mutex> lock(start_mtx_);
    start_cv_.wait(lock, [this]
    {
        return started_;
    });
}

bool EventLoop::isInLoopThread() const
{
    return std::this_thread::get_id() == owner_thread_id_;
}