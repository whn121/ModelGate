#include "ThreadPool/IoThreadPool.h"
#include "Common/Config.h"
#include "Logger/AsyncLogger.h"
#include "Net/Connection.h"
#include <future>
#include <unistd.h>
#include <utility>

IoThreadPool::IoThreadPool(int num)
    : num_(num > 0 ? num : 8), max_connections_(static_cast<size_t>(Config::instance().max_connections))
{
    for (int i = 0; i < num_; ++i)
    {
        loops_.emplace_back(std::make_unique<EventLoop>());
    }
    try
    {
        for (int i = 0; i < num_; ++i)
            threads_.emplace_back([this, i] { worker(i); });
    }
    catch (...)
    {
        // No work can have been submitted before construction returns. Stop and
        // join directly: drain callbacks require fully started EventLoop owners.
        for (auto &loop : loops_)
            loop->stop();
        for (auto &thread : threads_)
            if (thread.joinable())
                thread.join();
        throw;
    }

    // 所有子 EventLoop 都记录了实际运行线程后，构造函数才返回。
    for (auto &loop : loops_)
    {
        loop->waitUntilStarted();
    }
}

IoThreadPool::~IoThreadPool()
{
    stop();
}

void IoThreadPool::submit(int afd)
{
    if (stop_ || !buildconn_)
    {
        ::close(afd);
        return;
    }
    int idx = static_cast<int>(next_++ % static_cast<size_t>(num_)); // 轮询选择EventLoop
    EventLoop *loop = loops_[idx].get();

    // 把“创建连接并注册”整个任务投递到子线程
    if (!loop->runInLoop(
            [this, loop, afd, workCallback = workCallback_]
            {
                if (!loop->acceptsConnections())
                {
                    ::close(afd);
                    return;
                }

                // 连接数上限：在 loop 线程里判断，计数与连接生命周期一致
                auto count = active_connections_.load(std::memory_order_relaxed);
                for (;;)
                {
                    if (max_connections_ > 0 && count >= max_connections_)
                    {
                        ::close(afd);
                        return;
                    }
                    if (active_connections_.compare_exchange_weak(count, count + 1,
                                                                  std::memory_order_relaxed))
                        break;
                }
                // 连接工厂已解耦到上层（buildconn_），此处不再直接创建协议对象

                if (buildconn_)
                {
                    auto conn = buildconn_(afd, loop);

                    conn->init();
                    conn->setcloseCallback(
                        [this, loop](int fd)
                        {
                            active_connections_.fetch_sub(1, std::memory_order_relaxed);
                            loop->removeConnection(fd);
                        });
                    conn->setCallBack(workCallback);

                    // Inject the protocol-agnostic business handler.
                    conn->setBusinessHandler(businessHandler_);

                    loop->updateChannel(conn->getChannel(), EPOLLIN);
                    loop->updateConnection(conn);
                }
                else
                    ::close(afd);
            }))
        ::close(afd);
}

void IoThreadPool::worker(int idx)
{
    loops_[idx]->loop(); // 启动事件循环（阻塞）
}

void IoThreadPool::closeAllConnections()
{
    std::vector<std::future<void>> futures;
    futures.reserve(loops_.size());

    // 向每个 EventLoop 投递关闭请求。
    for (auto &loop : loops_)
    {
        auto done = std::make_shared<std::promise<void>>();
        futures.emplace_back(done->get_future());

        loop->closeAllConnections([done]() { done->set_value(); });
    }

    // 等待所有 EventLoop 都已执行关闭请求。
    // 此时部分连接仍可能有业务任务正在运行。
    for (auto &future : futures)
    {
        future.wait();
    }
}

void IoThreadPool::waitForPendingCallbacks()
{
    std::vector<std::future<void>> futures;
    futures.reserve(loops_.size());

    // 在每个 EventLoop 中投递一个屏障任务。
    for (auto &loop : loops_)
    {
        auto done = std::make_shared<std::promise<void>>();
        futures.emplace_back(done->get_future());

        if (!loop->runInLoop([done]() { done->set_value(); }))
            done->set_value();
    }

    // 所有屏障都完成后，调用前已排队的回调已处理。
    for (auto &future : futures)
    {
        future.wait();
    }
}

void IoThreadPool::stop()
{
    bool expected = false;
    if (!stop_.compare_exchange_strong(expected, true))
        return;

    // 停机前 drain：在停止 EventLoop 之前，让每个 loop 线程
    // 对所有仍待认领的关闭请求执行一次最终收尾。
    // 这一步保证即使 Server::stop() 的调用顺序被修改，
    // 也不会出现 closeCallBack_ 永久悬挂。
    {
        std::vector<std::future<void>> drainFutures;
        drainFutures.reserve(loops_.size());

        for (auto &loop : loops_)
        {
            auto done = std::make_shared<std::promise<void>>();
            drainFutures.emplace_back(done->get_future());

            EventLoop *rawLoop = loop.get();
            const bool queued = loop->runInLoop(
                [rawLoop, done]()
                {
                    rawLoop->drainClosingConnections();
                    done->set_value();
                });

            // EventLoop 已拒绝投递时立即完成屏障，避免 wait 死锁。
            // 此时该 loop 已经停止，drain 也不再可能执行。
            if (!queued)
                done->set_value();
        }

        for (auto &future : drainFutures)
        {
            future.wait();
        }
    }

    for (auto &loop : loops_)
        loop->stop();
    for (auto &t : threads_)
        if (t.joinable())
            t.join();
}

void IoThreadPool::setCallBack(std::function<TaskQueue::PushResult(Task &&)> cb)
{
    workCallback_ = std::move(cb);
}

void IoThreadPool::setbuildconn(std::function<std::shared_ptr<Connection>(int afd, EventLoop *loop)> bconn)
{
    buildconn_ = bconn;
}

void IoThreadPool::setBusinessHandler(BusinessHandler handler)
{
    businessHandler_ = std::move(handler);
}
