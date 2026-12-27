#include "Net/Connection.h"
#include "HttpRequest.h"
#include "Logger/AsyncLogger.h"
#include "Metrics/Metrics.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/uio.h> //解决buffer一次只能读一块, 减少系统调用
#include <utility>
#include <queue>
#include <atomic>


// 构造函数：转移 Channel 和 Protocol 的所有权，保存 EventLoop 指针
Connection::Connection(int afd, std::unique_ptr<Channel> channel, EventLoop* loop,
                       std::unique_ptr<Protocol> protocol)
    : afd_(afd), loop_(loop), channel_(std::move(channel)), protocol_(std::move(protocol))
{
    sockaddr_storage peer{};socklen_t size=sizeof peer;char host[INET6_ADDRSTRLEN]{};
    if(::getpeername(afd_,reinterpret_cast<sockaddr*>(&peer),&size)==0){
        if(peer.ss_family==AF_INET)inet_ntop(AF_INET,&reinterpret_cast<sockaddr_in*>(&peer)->sin_addr,host,sizeof host);
        else if(peer.ss_family==AF_INET6)inet_ntop(AF_INET6,&reinterpret_cast<sockaddr_in6*>(&peer)->sin6_addr,host,sizeof host);
    }
    peer_address_=host[0]?host:"unknown";
}

Connection::~Connection()
{
    releaseOutput(SIZE_MAX);
    // 如果 finishClose 已经关过，afd_ == -1，避免重复 close
    if (afd_ != -1)
    {
        ::close(afd_);
        afd_ = -1;
    }
}

// ---------- 读事件处理 ----------
void Connection::read()
{
    // 对端EOF后不再读取, 但允许已收到的请求完成处理
    if (!readingAllowed())
    {
        return;
    }

    static constexpr size_t EXTRA_BUF_SIZE = 65536;
    char extrabuf[EXTRA_BUF_SIZE];

    bool protocol_error = false;
    std::size_t turn_bytes=0;

    // 循环读到 EAGAIN：一次事件把内核缓冲区取干净，减少 epoll 唤醒次数。
    // 但每读一段就立刻解析，所以恶意 body_len 不会在解析前把输入缓冲撑大。
    while (readingAllowed())
    {
        if(turn_bytes>=256*1024)break; // LT epoll will reschedule; do not starve other fds.
        // 保证 Buffer 至少有一些可写空间
        size_t writable = inBuffer_.writableBytes();
        if (writable == 0) {
            inBuffer_.enableWrite(EXTRA_BUF_SIZE);
            writable = inBuffer_.writableBytes();
        }

        // A single read can leave at most 64 KiB of the next request buffered.
        writable = std::min(writable, EXTRA_BUF_SIZE);
        struct iovec vec[2];
        vec[0].iov_base = inBuffer_.beginWrite();
        vec[0].iov_len  = writable;
        vec[1].iov_base = extrabuf;
        vec[1].iov_len = EXTRA_BUF_SIZE - writable;

        ssize_t n = readv(afd_, vec, 2);  // 一次性读两块

        if (n > 0)
        {
            lastRead_ = std::chrono::steady_clock::now();
            if (!requestDispatched_ && firstByte_ == std::chrono::steady_clock::time_point{})
                firstByte_ = lastRead_;
            if (timedOut(lastRead_))
            {
                handleClose();
                return;
            }
            const size_t bytes = static_cast<size_t>(n);
            turn_bytes+=bytes;

            if (bytes <= writable)
            {
                inBuffer_.moveWritePtr(bytes);
            }
            else
            {
                inBuffer_.moveWritePtr(writable);
                inBuffer_.bufferAppend(extrabuf, bytes - writable);
            }

            updateActiveTime();

            // 每读一段先解析：非法长度在这里就被拦下，缓冲不会被撑大
            if (!drainFrames())
            {
                protocol_error = true;
                break;
            }
            continue;   // 还有数据就继续读，直到 EAGAIN
        }

        if (n == 0)
        {
            // 对端关闭写方向：不能立即关连接，缓冲里可能还有完整请求要处理
            peerReadClosed_ = true;

            // 停止读事件关注, 避免半关闭后反复触发读事件
            updateReadInterest();
            break;
        }

        // n < 0
        if (errno == EINTR) continue;                                  // 信号中断，重试
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;            // 内核缓冲区空了

        handleClose();
        return;
    }

    if (!protocol_error)
    {
        // 覆盖两种情况：本次一个字节都没读到、但缓冲里还留着上次的半包；
        // 以及读到 EOF 后，把残留的完整帧处理完
        (void)drainFrames();
    }

    // EOF 后检查业务任务与输出是否全部排空。
    advanceAfterResponse();
}

// 每轮只投递一帧。上一响应排空后，advanceAfterResponse 再处理流水线中的下一帧。
// 返回 false 表示连接已进入关闭流程（协议错误），调用方应停止继续读。
bool Connection::drainFrames()
{
    if (requestDispatched_)
    {
        if (!keepAlive_)
            inBuffer_.moveReadPtr(inBuffer_.getreadable());
        updateReadInterest();
        return true;
    }
    ParseResult res = protocol_->parse(inBuffer_);

    if (res == ParseResult::OK)
    {
        // 连接已经进入关闭流程，不再接受新的业务请求
        if (!isConnected())
        {
            return false;
        }

        bindTenant({});
        requestDispatched_ = true;
        // 解析成功，封装任务投递给业务线程池
        Task task;
        task.message_ = protocol_->getMessage();  // 取出解析好的请求消息

        if (auto *request = std::any_cast<HttpRequest>(&task.message_))
        {
            request->received_at = firstByte_;
            keepAlive_ = request->keep_alive;
        }
        if (taskInitializer_)
            taskInitializer_(task, peer_address_);
        auto msg = std::move(task.message_);
        auto handler = businessHandler_;          // 复制一份，避免成员被并发改

        // 用 weak_ptr 捕获：任务排队期间连接可以正常释放，
        // 执行时提升失败就跳过，不会把连接寿命拖到任务执行完
        std::weak_ptr<Connection> weakself = shared_from_this();

        task.run_ = [weakself, msg = std::move(msg), handler = std::move(handler)]()
        {
            auto self = weakself.lock();
            // 对象仍存活, 不代表链接仍允许启动新的业务处理
            if (!self || !self->isConnected()) return;

            if (handler)
            {
                handler(self, msg);
            }
        };

        task.onComplete_ = [weakself]()
        {
            if (auto self = weakself.lock())
            {
                self->onTaskComplete();
            }
        };

        protocol_->reset();
        if (!keepAlive_)
            inBuffer_.moveReadPtr(inBuffer_.getreadable());
        updateReadInterest();
        enqueueTask(std::move(task));
        return true;
    }

    if (res == ParseResult::ERROR)
    {
        // 协议错误：尝试获取协议层预置的错误响应
        auto errResp = protocol_->getErrorResponse();
        if (errResp.has_value())
        {
            bindTenant({});
            requestDispatched_ = true;
            protocol_->reset();
            sendResponse(errResp.value());
            finishResponse(false);
        }
        else
        {
            // 协议层没有提供错误响应，直接关闭连接
            handleClose();
        }
        return false;
    }

    // NEED_MORE: 普通情况下保留半包, 等待后续数据
    // 但如果对端已经EOF, 就不可能再收到剩余字节
    if (peerReadClosed_ && inBuffer_.getreadable() > 0)
    {
        LOG_WARN("Connection fd=" + std::to_string(afd_) + " peer EOF with incomplete frame; discarding "
                 + std::to_string(inBuffer_.getreadable()) + " bytes");

        // 丢弃 EOF 时仍不完整的尾帧。
        // 前面已经成功解析的完整请求不受影响。
        inBuffer_.moveReadPtr(inBuffer_.getreadable());
    }

    return true;
}

// ---------- 写事件处理 ----------
void Connection::write()
{
    if (state_ != State::Connected)
        return;
    if (timedOut(std::chrono::steady_clock::now()))
    {
        handleClose();
        return;
    }

    while (outBuffer_.getreadable() > 0)
    {
         //MSG_NOSIGNAL 用于避免向已经断开的对端发送数据时, 因为 SIGPIPE 导致整个进程意外终止
        ssize_t n = send(afd_, outBuffer_.peek(), outBuffer_.getreadable(), MSG_NOSIGNAL);
        if (n > 0)
        {
            outBuffer_.moveReadPtr(n);
            releaseOutput(static_cast<std::size_t>(n));   // 发送成功，移动读指针

            updateActiveTime();
        }
        else if (n == 0)
        {
            handleClose();
            return;
        }
        else
        {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break; // 资源暂时不可用，等待下次
            handleClose();
            return;
        }
    }

    // 发送缓冲区已空：取消 EPOLLOUT
    // 关键：先改 Channel 内存状态，再同步给 epoll
    if (outBuffer_.getreadable() == 0)
    {
        channel_->disableWriting();
        loop_->updateChannelEvent(channel_.get(), channel_->getEvents());
    }

    // 发送进度可能把队列从高水位降到低水位, 这时要恢复读取
    // 注意：不管 outBuffer_ 是否排空都要检查, 部分发送也会让水位下降
    updateReadInterest();

    // 如果对端已经EOF, 检查能否完成最终关闭
    if (outBuffer_.getreadable() == 0)
    {
        advanceAfterResponse();
    }
}

// 发送业务响应（内部编码）。
// 兼容旧调用点：编码放在**调用方线程**做（协议 encode 已是 const 且无状态），
// 真正的入队/flush 仍然投递到 IO 线程。
void Connection::sendResponse(const std::any& response)
{
    // Dropping a response while closing is intentional: an async completion
    // may arrive after the peer has gone away.
    if (!isConnected()) return;

    std::string data;
    try
    {
        data = protocol_->encode(response);
    }
    catch (const std::exception& e)
    {
        LOG_ERROR("Response encoding failed: " + std::string(e.what()));
        // 编码失败要回到 IO 线程关闭连接（handleClose 有线程归属要求）
        std::weak_ptr<Connection> weakself = shared_from_this();
        loop_->runInLoop([weakself]
        {
            if (auto self = weakself.lock()) self->handleClose();
        });
        return;
    }

    sendRaw(std::move(data));
}

bool Connection::OutputBudget::Level::fits(std::size_t high, std::size_t n)
{
    if (paused && bytes <= high / 2)
        paused = false;
    if (n > high - bytes)
        paused = true;
    return !paused;
}
std::string Connection::OutputBudget::metrics()
{
    std::lock_guard<std::mutex> lock(mutex);
    return "modelgate_send_global_bytes " + std::to_string(global.bytes) +
           "\nmodelgate_send_global_peak_bytes " + std::to_string(peak) +
           "\nmodelgate_send_tenant_peak_bytes " + std::to_string(tenantPeak) +
           "\nmodelgate_send_active_tenants " + std::to_string(tenants.size()) + "\n";
}
void Connection::bindTenant(const std::string &tenant)
{
    std::lock_guard<std::mutex> lock(budget_->mutex);
    if (!outstanding_.bytes)
        tenant_ = tenant;
}
// A single mutex protects all three levels. Never call into the event loop or
// acquire task/send locks while holding it. A trial does not allocate a tenant.
bool Connection::fitsOutput(std::size_t n)
{
    if (!outstanding_.fits(outputHigh_, n))
        return false;
    if (!budget_->high)
        return true;
    auto it = budget_->tenants.find(tenant_);
    return (it == budget_->tenants.end() || it->second.fits(budget_->tenantHigh, n)) &&
           n <= budget_->tenantHigh && budget_->global.fits(budget_->high, n);
}
void Connection::reserveOutput(std::size_t n)
{
    if (budget_->high)
    {
        auto &tenant = budget_->tenants[tenant_];
        tenant.bytes += n;
        budget_->global.bytes += n;
        budget_->peak = std::max(budget_->peak, budget_->global.bytes);
        budget_->tenantPeak = std::max(budget_->tenantPeak, tenant.bytes);
    }
    outstanding_.bytes += n;
    auto peak = Metrics::conn_max_send_queue_bytes.load();
    while (outstanding_.bytes > peak &&
           !Metrics::conn_max_send_queue_bytes.compare_exchange_weak(peak, outstanding_.bytes)) {}
}
void Connection::releaseOutput(std::size_t n)
{
    {
        std::lock_guard<std::mutex> lock(budget_->mutex);
        // Close can race a rejected callback; only the first return owns the bytes.
        n = std::min(n, outstanding_.bytes);
        outstanding_.bytes -= n;
        if (n && budget_->high)
        {
            budget_->global.bytes -= n;
            auto it = budget_->tenants.find(tenant_);
            it->second.bytes -= n;
            if (!it->second.bytes)
                budget_->tenants.erase(it);
        }
    }
    budget_->changed.notify_all();
}

// 发送已编码的字节：任意线程可调，入队/flush 投递到 IO 线程执行
bool Connection::sendRaw(std::string data)
{
    // Reserve capacity before capturing bytes in EventLoop callbacks. Includes all stages
    // through successful send(2); workers wait while IO keeps draining the socket.
    for(std::size_t pos=0;pos<data.size();) {
        const std::size_t n=std::min<std::size_t>(16384,data.size()-pos);
        {
            std::unique_lock<std::mutex> lock(budget_->mutex);
            // Low water alone is insufficient when a chunk exceeds half the cap.
            // Reserve only if the entire chunk still fits after waking.
            auto ready = [&] { return !requestAlive() || fitsOutput(n); };
            const auto stamp = responseDeadlineNs_.load();
            const auto deadline = stamp
                                      ? std::chrono::steady_clock::time_point(std::chrono::nanoseconds(stamp))
                                      : std::chrono::steady_clock::time_point::max();
            if (std::chrono::steady_clock::now() >= deadline)
            {
                lock.unlock();
                close();
                return false;
            }
            if(loop_->isInLoopThread()) {
                if(!ready()) { lock.unlock(); close(); return false; }
            }
            else
            {
                if (!ready())
                    Metrics::conn_send_budget_waits.fetch_add(1, std::memory_order_relaxed);
                if (!budget_->changed.wait_until(
                        lock,
                        std::min(deadline, std::chrono::steady_clock::now() +
                                               std::chrono::milliseconds(outputTimeoutMs_)),
                        ready))
                {
                    lock.unlock(); close(); return false;
                }
            }
            if(!requestAlive())return false;
            if (std::chrono::steady_clock::now() >= deadline)
            {
                lock.unlock();
                close();
                return false;
            }
            reserveOutput(n);
        }
        pendingSendCallbacks_.fetch_add(1);
        try {
            std::weak_ptr<Connection> weak=shared_from_this();
            const bool ok=loop_->runInLoop([weak,part=data.substr(pos,n)]() mutable {
                if(auto self=weak.lock()) {
                    self->pendingSendCallbacks_.fetch_sub(1);
                    self->enqueueEncoded(std::move(part));
                }
            });
            if(!ok){pendingSendCallbacks_.fetch_sub(1);releaseOutput(n);return false;}
        }catch(...){pendingSendCallbacks_.fetch_sub(1);releaseOutput(n);throw;}
        pos+=n;
    }
    return isConnected();
}
bool Connection::trySendRaw(std::string data)
{
    const auto n = data.size();
    {
        std::lock_guard<std::mutex> lock(budget_->mutex);
        if (!requestAlive())
            return false;
        const auto stamp = responseDeadlineNs_.load();
        if (stamp && std::chrono::steady_clock::now() >=
                         std::chrono::steady_clock::time_point(std::chrono::nanoseconds(stamp)))
            return false;
        if (!n)
            return true;
        if (!fitsOutput(n))
            return false;
        reserveOutput(n);
    }
    pendingSendCallbacks_.fetch_add(1);
    try
    {
        std::weak_ptr<Connection> weak = shared_from_this();
        if (loop_->runInLoop([weak, part = std::move(data)]() mutable {
                if (auto self = weak.lock())
                {
                    self->pendingSendCallbacks_.fetch_sub(1);
                    self->enqueueEncoded(std::move(part));
                }
            }))
            return true;
    }
    catch (...)
    {
        pendingSendCallbacks_.fetch_sub(1);
        releaseOutput(n);
        throw;
    }
    pendingSendCallbacks_.fetch_sub(1);
    releaseOutput(n);
    return false;
}
void Connection::finishResponse(bool allow_reuse)
{
    std::weak_ptr<Connection> weak = shared_from_this();
    loop_->runInLoop(
        [weak, allow_reuse]
        {
            if (auto self = weak.lock())
            {
                self->keepAlive_ = self->keepAlive_ && allow_reuse;
                self->responseFinished_ = true;
                self->advanceAfterResponse();
            }
        });
}

// 在 IO 线程里：把字节放进发送队列 → flush → 检查 EOF 收尾
void Connection::enqueueEncoded(std::string data)
{
    if (!isConnected()) return;
    if (timedOut(std::chrono::steady_clock::now()))
    {
        handleClose();
        return;
    }

    bool queueFull = false;

    {
        std::lock_guard<std::mutex> lock (sendMutex_);

        // 使用减法比较, 避免 size 相加时发生整数溢出
        if (data.size() > MAX_SEND_QUEUE_BYTES || sendQueueBytes_ > MAX_SEND_QUEUE_BYTES - data.size())
        {
            queueFull = true;
        }
        else
        {
            sendQueueBytes_ += data.size();
            sendQueue_.push(std::move(data));
        }
    }

    if (queueFull)
    {
        LOG_WARN("Connection fd=" + std::to_string(afd_) + " sendQueue exceeds limit; closing connection");
        handleClose();
        return;
    }

    flushSendQueue();

    // flush 后再次检查：若已排空，可以完成 EOF 收尾；若仍有数据，检查会返回
    advanceAfterResponse();
}

Channel* Connection::getChannel()
{
    return channel_.get();
}

void Connection::setcloseCallback(std::function<void(int)> close)
{
    closeCallBack_ = close;
}

// 初始化：将 Channel 的回调绑定到 Connection 的成员函数
void Connection::init()
{
    //不能活的强引用,要不然循环引用了,无法析构计数不会归零
    std::weak_ptr<Connection> weakself = shared_from_this();   // 获得自身的weak_ptr，防止回调中对象被释放

    channel_->setreadCallBack([weakself]
    {
        if (auto self = weakself.lock())
            self->read();
    });
    channel_->setwriteCallBack([weakself]
    {
        if (auto self = weakself.lock())
            self->write();
    });
    channel_->setcloseCallBack([weakself]
    {
        if (auto self = weakself.lock())
            self->close();
    });
}

void Connection::setCallBack(std::function<TaskQueue::PushResult(Task&&)> callback)
{
    workSubmitCallback_ = std::move(callback);
}

void Connection::close()
{
    {
        std::lock_guard<std::mutex> lock (taskMutex_);
        taskSchedulingStopped_ = true;
        closeCallbackPending_ = true;
    }

    std::weak_ptr<Connection> weakself = shared_from_this();
    
    const bool accepted = loop_->runInLoop([weakself]
    {
        if (auto self = weakself.lock())
        {
            self->handleClose();
        }
    });

    if (!accepted)
    {
        // closeCallbackPending_ 保持 true，由 IoThreadPool::stop() 中的
        // drainClosingConnections() 在 EventLoop 线程认领并执行 closeCallBack_
        // 不得在当前线程直接操作 Channel 或 finishClose()
    }
}

// 返回距离上次活跃经过的秒数
    int64_t Connection::idleSeconds() const
    {
        auto now = std::chrono::steady_clock::now();
        return std::chrono::duration_cast<std::chrono::seconds>(now - last_active_).count();
    }

void Connection::handleClose()
{
    // 首次关闭: 只有一个线程能从Connected进入Closing
    State expected = State::Connected;
    if (!state_.compare_exchange_strong(expected, State::Closing))
    {
        // 如果已经进入 Closing，尝试补做此前未完成的最终关闭。
        // 本函数必须运行在所属 EventLoop 线程。
        if (expected != State::Closing) return;

        finalizeCloseIfPending();
        
        return;
    }

    releaseOutput(SIZE_MAX);
    LOG_INFO("handleClose: fd=" + std::to_string(afd_));

    // 优雅关闭写端：告诉对端我们不再发数据
    // 注意：shutdown 不关闭 fd，真正的 close 在 finishClose()
    if (afd_ != -1)
    {
        ::shutdown(afd_, SHUT_WR);
    }

    // 通知 EventLoop / Server 清理
    bool deferFinalClose = false;

    // 清理尚未开始执行的业务任务
    {
        std::lock_guard<std::mutex> lock (taskMutex_);
        while (!pendingTasks_.empty())
        {
            pendingTasks_.pop();
        }

        // taskRunning_ 表示已有任务被调用, 或正在执行
        // 这种情况下, 不能立即清理业务资源
        deferFinalClose = taskRunning_;
        closeCallbackPending_ = deferFinalClose;
    }

    // 清空还在sendQueue_中排队的响应
    {
        std::lock_guard<std::mutex> lock(sendMutex_);
        while (!sendQueue_.empty())
        {
            sendQueue_.pop();
        }
        sendQueueBytes_ = 0;
    }

    // 释放两个Buffer中仍未消费的逻辑数据
    // 这里只清空缓冲区内容, 不释放底层vector的容量
    inBuffer_.moveReadPtr(inBuffer_.getreadable());
    outBuffer_.moveReadPtr(outBuffer_.getreadable());

    if (deferFinalClose)
    {
        // 先从epoll移除该链接, 避免他继续接受网络事件
        // 暂时保留connections_映射和fd, 等待业务任务完成
        loop_->removeChannel(channel_.get());

        LOG_INFO("handleClose: defer final close until task completion, fd=" + std::to_string(afd_));

        return;
    }

    // 没有待完成任务，沿用原来的关闭回调。
    // IoThreadPool 回调负责业务清理、removeConnection 和 finishClose。
    if (closeCallBack_)
    {
        closeCallBack_(afd_);
    }
}

void Connection::advanceAfterResponse()
{
    if (!isConnected() || (requestDispatched_ ? !responseFinished_ : !peerReadClosed_))
        return;
    // 条件一：没有正在执行或等待中的业务任务。
    bool tasksDrained = false;

    {
        std::lock_guard<std::mutex> lock(taskMutex_);
        tasksDrained = !taskRunning_ && pendingTasks_.empty();
    }

    if (!tasksDrained)
    {
        return;
    }

    // 条件二：没有等待 EventLoop 执行的发送回调。
    if (pendingSendCallbacks_.load(std::memory_order_acquire) != 0)
    {
        return;
    }

    // 条件三：没有仍在 sendQueue_ 中等待合并的消息。
    bool queuedResponsesEmpty = false;

    {
        std::lock_guard<std::mutex> lock(sendMutex_);
        queuedResponsesEmpty = sendQueue_.empty();
    }

    if (!queuedResponsesEmpty)
    {
        return;
    }

    // 条件四：outBuffer_ 中没有尚未发送的字节。
    if (outBuffer_.getreadable() != 0)
    {
        return;
    }

    if (!requestDispatched_ || !keepAlive_)
    {
        handleClose();
        return;
    }

    // Only the owning loop can advance the HTTP exchange. A later request
    // gets its own deadlines and cannot overwrite the previous response.
    requestDispatched_ = false;
    responseFinished_ = false;
    keepAlive_ = false;
    responseDeadlineNs_ = 0;
    firstByte_ = inBuffer_.getreadable() ? lastRead_ : std::chrono::steady_clock::time_point{};
    // Reading stops as soon as a pipelined prefix is buffered. Start the
    // receive budget when reads can resume. Keep the prefix arrival time for
    // the independent queue and request deadlines.
    receiveStart_ = std::chrono::steady_clock::now();
    if (!drainFrames())
        return;
    if (!requestDispatched_ && peerReadClosed_)
    {
        handleClose();
        return;
    }
    updateReadInterest();
}

void Connection::finishClose()
{
    if(state_ == State::Closed)
    {
        return;
    }


    state_ = State::Closed;

    // 真正关闭 fd，避免 pendingConnections_ 延迟析构期间占着 fd
    if (afd_ != -1)
    {
        ::close(afd_);
        afd_ = -1;
    }

    LOG_INFO("finishClose done");
}

void Connection::finalizeCloseIfPending()
{
    bool needFinalize = false;

    {
        std::lock_guard<std::mutex> lock(taskMutex_);

        // 只有业务任务已结束、且最终关闭仍待处理时才能认领。
        // 认领和清零在同一临界区内完成，保证并发调用只有一个认领者。
        if (closeCallbackPending_ && !taskRunning_)
        {
            closeCallbackPending_ = false;
            needFinalize = true;
        }
    }

    if (needFinalize && closeCallBack_)
    {
        // 该回调由 IoThreadPool 注入，内部会执行
        // 业务清理 + loop->removeConnection(fd)。
        // 因此本函数必须在 EventLoop 线程调用。
        closeCallBack_(afd_);
    }
}
void Connection::forceCloseOnLoopStop()
{
    // 强制进入Closing 若已经是closing/Closed, CAS失败, 继续走认领
    State expected = State::Connected;
    state_.compare_exchange_strong (expected, State::Closing);
    releaseOutput(SIZE_MAX);

    // 标记待最终关闭：即使之前从未调用过 close()，也要让 finalizeCloseIfPending 认领
    {
        std::lock_guard<std::mutex> lock(taskMutex_);
        closeCallbackPending_ = true;
    }

    // 立即尝试认领。若 taskRunning_ == true，closeCallbackPending_ 保持 true，
    // 由 EventLoop::loop() 退出阶段的二次扫描完成收尾。
    finalizeCloseIfPending();
}

void Connection::handleTaskSubmitFailure(TaskQueue::PushResult result)
{
    if (result == TaskQueue::PushResult::Success)
    {
        return;
    }

    // 将等待任务转移到局部队列, 避免持锁销毁任务对象
    std::queue<Task> cancelledTasks;

    {
        std::lock_guard<std::mutex> lock(taskMutex_);

        // 拒绝后不再允许本链接继续调度任务
        taskSchedulingStopped_ = true;

        // 被拒绝的任务没有进入 Worker，归还调度槽位。
        taskRunning_ = false;

        // 不调用这些任务的 onComplete_：
        // 它们的完成回调会推进 FIFO，可能造成递归调度。
        cancelledTasks.swap(pendingTasks_);
    }

    if (result == TaskQueue::PushResult::Full)
    {
        LOG_ERROR("Connection fd=" + std::to_string(afd_) + " work queue full; stopping task scheduling");
    }
    else 
    {
        LOG_ERROR("Connection fd=" + std::to_string(afd_) + " work queue stopped; stopping task scheduling");
    }

    // 在锁外销毁被取消的等待任务。
    while (!cancelledTasks.empty()) 
    {
        cancelledTasks.pop();
    }

    const std::string body = "{\"error\":{\"code\":\"WORK_QUEUE_FULL\",\"message\":\"WORK_QUEUE_FULL\","
                             "\"type\":\"modelgate_error\"}}";
    sendRaw("HTTP/1.1 503 Service Unavailable\r\nContent-Type: application/json\r\nConnection: "
            "close\r\nContent-Length: " +
            std::to_string(body.size()) + "\r\n\r\n" + body);
    finishResponse(false);
}

void Connection::enqueueTask(Task task)
{
    Task nextTask;
    bool needSubmit = false;
    bool queueFull = false;

    {
        std::lock_guard<std::mutex> lock(taskMutex_);

        if (!isConnected() || !workSubmitCallback_ || taskSchedulingStopped_) return;

        // 队列满时不接收新的任务, 避免单个链接无限积压
        if (pendingTasks_.size() >= MAX_PENDING_TASKS) 
        {
            queueFull = true;
            taskSchedulingStopped_ = true;
        }
        else 
        {
            pendingTasks_.push(std::move(task));

            if (!taskRunning_)
            {
                taskRunning_ = true;

                nextTask = std::move(pendingTasks_.front());
                pendingTasks_.pop();

                needSubmit = true;
            }
        }
    }

    // 不能持有taskMutex_ 调用 handleClose
    // 因为关闭流程会获得taskMutex_
    if (queueFull)
    {
        LOG_WARN("Connection fd=" + std::to_string(afd_) + " pending task queue full; closing connection");

        // 尝试发送一个明确的拥塞错误
        try
        {
            const std::string body = "{\"error\":\"SERVER_BUSY_PENDING_QUEUE_FULL\"}";
            sendRaw("HTTP/1.1 503 Service Unavailable\r\n"
                    "Content-Type: application/json\r\nContent-Length: " +
                    std::to_string(body.size()) +
                    "\r\nConnection: close\r\n\r\n" + body);
        }
        catch (...)
        {
            // The overload response is best effort; always finish closing the connection.
        }
        close();
        return;
    }

    if (needSubmit && workSubmitCallback_)
    {
        const auto result = workSubmitCallback_ (std::move (nextTask));
        
        if (result != TaskQueue::PushResult::Success)
        {
            handleTaskSubmitFailure(result);
        }
    }
}

void Connection::onTaskComplete()
{
    Task nextTask;
    bool needSubmit = false;
    bool noMoreTasks = false;
    bool needFinalizeClose = false;

    {
        std::lock_guard<std::mutex> lock(taskMutex_);

        //  如果链接已经进入终止关闭流程, 不再调度后续业务任务
        if (state_.load() != State::Connected || taskSchedulingStopped_) 
        {
            while (!pendingTasks_.empty())
            {
                pendingTasks_.pop();
            }

            taskRunning_ = false;
            noMoreTasks = true;

            // 只标记需要投递，不在锁内清零。
            // 清零与认领由 finalizeCloseIfPending() 在 EventLoop 线程原子完成，
            // 避免"投递失败但已清零"导致关闭丢失。
            if (closeCallbackPending_)
            {
                needFinalizeClose = true;
            }
        }

        else if (pendingTasks_.empty())
        {
            // 当前任务是最后一个任务
            taskRunning_ = false;
            noMoreTasks = true;
        }
        else
        {
            // 保持同一链接上的FIFO顺序
            nextTask = std::move(pendingTasks_.front());
            pendingTasks_.pop();

            taskRunning_ = true;
            needSubmit = true;
        }
    }

    // 继续执行下一个业务任务
    if (needSubmit)
    {
        const auto result = workSubmitCallback_ ? workSubmitCallback_ (std::move (nextTask)) : TaskQueue::PushResult::Stopped;

        if (result != TaskQueue::PushResult::Success)
        {
            handleTaskSubmitFailure (result);
        }
        return;
    }

    std::weak_ptr<Connection> weakself = shared_from_this();

    if (needFinalizeClose)
    {
        // 工作线程不能直接清理 EventLoop / Channel。
        // 回到所属 EventLoop，执行原有关闭回调。
        const bool queued = loop_->runInLoop([weakself]
        {
            if (auto self = weakself.lock())
            {
                self->finalizeCloseIfPending();
            }
        });

        if (!queued)
        {
            // 投递失败时 closeCallbackPending_ 保持 true，
            // 由 IoThreadPool::stop() 中的 drainClosingConnections() 在
            // EventLoop 线程兜底认领，不会丢失。
            LOG_ERROR("Connection: finalize close deferred to loop drain");
        }

        return;
    }
    if (noMoreTasks)
    {
        // 普通任务完成后, 检查对端EOF场景是否可以收尾
        const bool queued = loop_->runInLoop([weakself]
        {
            if (auto self = weakself.lock())
            {
                self->advanceAfterResponse();
            }
        });

        if (!queued)
        {
            {
                std::lock_guard<std::mutex> lock(taskMutex_);

                // 保留最终关闭请求, 避免投递失败后丢失关闭状态
                if (state_.load() == State::Closing && !taskRunning_)
                {
                    closeCallbackPending_ = true;
                }
            }

            LOG_ERROR("Connection: final close callback rejected by stopped loop");
        }
    }
}

void Connection::flushSendQueue()
{
    if (state_ != State::Connected)
    {
        return;
    }

    std::queue<std::string> temp;
    {
        std::lock_guard<std::mutex> lock(sendMutex_);
        temp.swap(sendQueue_);
        sendQueueBytes_ = 0;
    }

    while (!temp.empty())
    {
        auto& msg = temp.front();
        const size_t currentBytes = outBuffer_.getreadable();

        // 在追加数据, 触发缓冲区扩容之前检查高水位
        // 使用减法比较, 避免currentBytes + msg.size() 溢出
        if (currentBytes > HIGH_WATER_MARK || msg.size() > HIGH_WATER_MARK - currentBytes)
        {
            LOG_WARN("Connection fd=" + std::to_string(afd_) + " outBuffer would exceed high water mark; closing");

            handleClose();
            return;
        }

        outBuffer_.bufferAppend(msg.data(), msg.size());
        temp.pop();
    }

    uint64_t current = static_cast<uint64_t>(outBuffer_.getreadable());
    uint64_t prev = Metrics::conn_max_send_queue_bytes.load(std::memory_order_relaxed);
    while (current > prev && !Metrics::conn_max_send_queue_bytes.compare_exchange_weak(prev, current, 
            std::memory_order_relaxed)) {}

    // 有数据待发 → 启用 EPOLLOUT
    if (outBuffer_.getreadable() > 0)
    {
        channel_->enableWriting();
        loop_->updateChannelEvent(channel_.get(), channel_->getEvents());
    }

    // 追加数据可能把队列推过高水位, 这时暂停读取
    // 放在 enableWriting 之后, 这样 disableReading 时 epoll 里还保留 EPOLLOUT
    updateReadInterest();
}

bool Connection::readingAllowed() const
{
    // TCP provides backpressure while a bounded prefix of a pipelined request
    // waits for the current response to finish.
    return isConnected() && !peerReadClosed_ && !readPausedForBackpressure_ &&
           !(requestDispatched_ && keepAlive_ && inBuffer_.getreadable() != 0);
}

void Connection::updateReadInterest()
{
    if (!isConnected())
        return;

    const auto pending = outBuffer_.getreadable();
    if (pending >= SEND_SOFT_HIGH_WATER)
        readPausedForBackpressure_ = true;
    else if (pending <= SEND_SOFT_LOW_WATER)
        readPausedForBackpressure_ = false;

    const bool enable = readingAllowed();
    if (enable == static_cast<bool>(channel_->getEvents() & EPOLLIN))
        return;
    if (enable)
        channel_->enableReading();
    else
        channel_->disableReading();
    loop_->updateChannelEvent(channel_.get(), channel_->getEvents());
}

bool Connection::timedOut(std::chrono::steady_clock::time_point now) const
{
    // Called only by the owning loop. Absolute receive time cannot be refreshed by drip traffic.
    if (!requestDispatched_)
        return now - receiveStart_ >= std::chrono::milliseconds(receiveTimeoutMs_);
    const auto deadline = responseDeadlineNs_.load();
    return deadline && now.time_since_epoch() >= std::chrono::nanoseconds(deadline);
}
