#include "RedisPool.h"
#include "RequestContext.h"
#include <algorithm>
#include <cerrno>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
namespace modelgate
{
using Clock = std::chrono::steady_clock;
namespace
{
bool Ready(redisContext *context, short events, RedisPool::Deadline deadline)
{
    for (;;)
    {
        const auto left =
            std::chrono::duration_cast<std::chrono::microseconds>(deadline - Clock::now()).count();
        if (left <= 0)
            return false;
        pollfd fd{context->fd, events, 0};
        const auto rc = ::poll(&fd, 1, static_cast<int>(std::min<long long>((left + 999) / 1000, 2000)));
        if (rc < 0 && errno == EINTR)
            continue;
        return rc > 0 && !(fd.revents & (POLLERR | POLLNVAL)) && (fd.revents & (events | POLLHUP));
    }
}
bool Flush(redisContext *context, RedisPool::Deadline deadline)
{
    int done = 0;
    while (!done)
        if (!Ready(context, POLLOUT, deadline) || redisBufferWrite(context, &done) != REDIS_OK)
            return false;
    return true;
}
redisReply *Read(redisContext *context, RedisPool::Deadline deadline)
{
    void *reply = nullptr;
    for (;;)
    {
        if (Clock::now() >= deadline || redisGetReplyFromReader(context, &reply) != REDIS_OK)
            return nullptr;
        if (reply)
            return static_cast<redisReply *>(reply);
        if (!Ready(context, POLLIN, deadline) || redisBufferRead(context) != REDIS_OK)
            return nullptr;
    }
}
bool Append(redisContext *context, const std::vector<std::string> &command)
{
    std::vector<const char *> argv;
    std::vector<size_t> sizes;
    for (const auto &item : command)
    {
        argv.push_back(item.data());
        sizes.push_back(item.size());
    }
    return !command.empty() &&
           redisAppendCommandArgv(context, argv.size(), argv.data(), sizes.data()) == REDIS_OK;
}
bool Initialize(redisContext *context, const std::vector<std::string> &command, RedisPool::Deadline deadline)
{
    if (!Append(context, command) || !Flush(context, deadline))
        return false;
    auto *reply = Read(context, deadline);
    const bool ok =
        reply && reply->type == REDIS_REPLY_STATUS && reply->str && std::string(reply->str) == "OK";
    if (reply)
        freeReplyObject(reply);
    return ok;
}
} // namespace
RedisPool::RedisPool(ModelGateConfig::Redis c) : config_(std::move(c)), slots_(config_.pool_size)
{
    if (!config_.enabled)
        return;
    // Resolve once at startup, outside every request deadline. Recreate the service to refresh DNS.
    addrinfo hints{};
    hints.ai_socktype = SOCK_STREAM;
    addrinfo *addresses = nullptr;
    std::string numeric;
    if (::getaddrinfo(config_.host.c_str(), nullptr, &hints, &addresses) == 0)
    {
        char host[NI_MAXHOST];
        for (auto *p = addresses; p; p = p->ai_next)
            if (::getnameinfo(p->ai_addr, p->ai_addrlen, host, sizeof host, nullptr, 0, NI_NUMERICHOST) == 0)
            {
                numeric = host;
                break;
            }
        ::freeaddrinfo(addresses);
    }
    config_.host = numeric;
}
RedisPool::~RedisPool()
{
    for (auto &s : slots_)
        if (s.context)
            redisFree(s.context);
}
void RedisPool::Sample(double us, bool wait)
{
    std::lock_guard<std::mutex> g(samples_mutex_);
    auto &v = wait ? waits_ : operations_;
    v.push_back(us);
    if (v.size() > 4096)
        v.pop_front();
}
std::size_t RedisPool::Borrow(std::string &error, Deadline deadline)
{
    auto start = Clock::now();
    std::unique_lock<std::mutex> lock(mutex_);
    auto ready = [&]
    { return std::any_of(slots_.begin(), slots_.end(), [](const Slot &s) { return !s.busy; }); };
    bool ok = available_.wait_until(
        lock, std::min(deadline, start + std::chrono::milliseconds(config_.pool_wait_ms)), ready);
    auto us = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
    wait_us_ += us;
    ++wait_count_;
    Sample(us, true);
    if (!ok || Clock::now() >= deadline)
    {
        ++timeouts_;
        error = Clock::now() >= deadline ? "REDIS_DEADLINE" : "REDIS_POOL_EXHAUSTED";
        return slots_.size();
    }
    for (std::size_t i = 0; i < slots_.size(); ++i)
        if (!slots_[i].busy)
        {
            slots_[i].busy = true;
            return i;
        }
    return slots_.size();
}
void RedisPool::Return(std::size_t i)
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        slots_[i].busy = false;
    }
    available_.notify_one();
}
bool RedisPool::Connect(Slot &slot, Deadline deadline)
{
    if (Clock::now() >= deadline || config_.host.empty())
        return false;
    if (slot.context && !slot.context->err)
        return true;
    if (slot.context)
        redisFree(slot.context);
    // Cached numeric address: request I/O never performs synchronous DNS.
    slot.context = redisConnectNonBlock(config_.host.c_str(), config_.port);
    ++reconnects_;
    if (!slot.context || slot.context->err || !Ready(slot.context, POLLOUT, deadline))
        return false;
    int error = 0;
    socklen_t size = sizeof error;
    if (::getsockopt(slot.context->fd, SOL_SOCKET, SO_ERROR, &error, &size) || error)
        return false;
    if (!config_.password_env.empty())
    {
        auto password = Env(config_.password_env);
        if (password.empty() || !Initialize(slot.context, {"AUTH", password}, deadline))
            return false;
    }
    return Initialize(slot.context, {"SELECT", std::to_string(config_.db)}, deadline);
}
std::vector<redisReply *> RedisPool::Pipeline(const std::vector<std::vector<std::string>> &commands,
                                              std::string &error, Deadline deadline)
{
    error.clear();
    if (commands.empty())
        return {};
    auto index = Borrow(error, deadline);
    if (index == slots_.size())
        return {};
    struct Guard
    {
        RedisPool *pool;
        std::size_t index;
        ~Guard()
        {
            pool->Return(index);
        }
    } guard{this, index};
    auto &slot = slots_[index];
    auto start = Clock::now();
    std::vector<redisReply *> replies;
    bool ok = false, command_error = false;
    try
    {
        replies.reserve(commands.size());
        const auto operation_deadline =
            std::min(deadline, start + std::chrono::milliseconds(config_.timeout_ms));
        ok = Connect(slot, operation_deadline);
        for (const auto &command : commands)
        {
            if (!ok)
                break;
            ok = Clock::now() < operation_deadline && Append(slot.context, command);
        }
        if (ok)
            ok = Flush(slot.context, operation_deadline);
        if (ok)
            for (std::size_t i = 0; i < commands.size(); ++i)
            {
                auto *reply = Read(slot.context, operation_deadline);
                if (!reply)
                {
                    ok = false;
                    break;
                }
                replies.push_back(reply);
                command_error |= reply->type == REDIS_REPLY_ERROR;
            }
    }
    catch (...)
    {
        ok = false;
    }
    auto us = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
    operation_us_ += us;
    ++operation_count_;
    commands_ += commands.size();
    Sample(us, false);
    const bool incomplete = !ok || replies.size() != commands.size();
    if (incomplete || command_error)
    {
        ++errors_;
        error = Clock::now() >= deadline ? "REDIS_DEADLINE" : "REDIS_UNAVAILABLE";
    }
    // Only a complete reply sequence leaves the socket aligned for another borrower.
    if (incomplete && slot.context)
    {
        redisFree(slot.context);
        slot.context = nullptr;
    }
    return replies;
}
redisReply *RedisPool::Command(const std::vector<std::string> &args, std::string &error, Deadline deadline)
{
    auto replies = Pipeline({args}, error, deadline);
    if (replies.empty())
        return nullptr;
    auto *reply = replies.front();
    if (!error.empty())
    {
        freeReplyObject(reply);
        return nullptr;
    }
    return reply;
}
nlohmann::json RedisPool::Stats() const
{
    std::size_t busy = 0;
    {
        std::lock_guard<std::mutex> g(mutex_);
        for (const auto &s : slots_)
            busy += s.busy;
    }
    nlohmann::json j = {{"redis_pool_capacity", slots_.size()},
                        {"redis_pool_in_use", busy},
                        {"redis_pool_timeouts_total", timeouts_.load()},
                        {"redis_errors_total", errors_.load()},
                        {"redis_operations_total", commands_.load()},
                        {"redis_pool_wait_seconds_sum", wait_us_.load() / 1e6},
                        {"redis_pool_wait_seconds_count", wait_count_.load()},
                        {"redis_operation_seconds_sum", operation_us_.load() / 1e6},
                        {"redis_operation_seconds_count", operation_count_.load()},
                        {"redis_reconnects_total", reconnects_.load()}};
    std::lock_guard<std::mutex> g(samples_mutex_);
    for (bool wait : {true, false})
    {
        const auto &samples = wait ? waits_ : operations_;
        std::vector<double> v(samples.begin(), samples.end());
        std::sort(v.begin(), v.end());
        for (auto percentile : {50, 95, 99})
            j[std::string(wait ? "redis_pool_wait_p" : "redis_operation_p") + std::to_string(percentile) +
              "_seconds"] = v.empty() ? 0 : v[(v.size() - 1) * percentile / 100] / 1e6;
    }
    return j;
}
} // namespace modelgate
