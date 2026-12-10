#include "RedisPool.h"
#include "RequestContext.h"
#include <algorithm>
namespace modelgate
{
using Clock = std::chrono::steady_clock;
RedisPool::RedisPool(ModelGateConfig::Redis c) : config_(std::move(c)), slots_(config_.pool_size) {}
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
std::size_t RedisPool::Borrow(std::string &error)
{
    auto start = Clock::now();
    std::unique_lock<std::mutex> lock(mutex_);
    auto ready = [&]
    { return std::any_of(slots_.begin(), slots_.end(), [](const Slot &s) { return !s.busy; }); };
    bool ok = available_.wait_until(lock, start + std::chrono::milliseconds(config_.pool_wait_ms), ready);
    auto us = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
    wait_us_ += us;
    Sample(us, true);
    if (!ok)
    {
        ++timeouts_;
        error = "REDIS_POOL_EXHAUSTED";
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
bool RedisPool::Connect(Slot &slot)
{
    if (slot.context && !slot.context->err)
        return true;
    if (slot.context)
        redisFree(slot.context);
    timeval timeout{config_.timeout_ms / 1000, (config_.timeout_ms % 1000) * 1000};
    slot.context = redisConnectWithTimeout(config_.host.c_str(), config_.port, timeout);
    ++reconnects_;
    if (!slot.context || slot.context->err)
        return false;
    redisSetTimeout(slot.context, timeout);
    if (!config_.password_env.empty())
    {
        const auto password = Env(config_.password_env);
        if (password.empty())
            return false;
        auto *r = static_cast<redisReply *>(
            redisCommand(slot.context, "AUTH %b", password.data(), password.size()));
        bool ok = r && r->type != REDIS_REPLY_ERROR;
        if (r)
            freeReplyObject(r);
        if (!ok)
            return false;
    }
    auto *r = static_cast<redisReply *>(redisCommand(slot.context, "SELECT %d", config_.db));
    bool ok = r && r->type != REDIS_REPLY_ERROR;
    if (r)
        freeReplyObject(r);
    return ok;
}
std::vector<redisReply *> RedisPool::Pipeline(const std::vector<std::vector<std::string>> &commands,
                                              std::string &error)
{
    error.clear();
    if (commands.empty())
        return {};
    auto index = Borrow(error);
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
    bool ok = false;
    try
    {
        ok = Connect(slot);
        for (const auto &command : commands)
        {
            if (!ok)
                break;
            std::vector<const char *> a;
            std::vector<size_t> n;
            for (const auto &s : command)
            {
                a.push_back(s.data());
                n.push_back(s.size());
            }
            ok = redisAppendCommandArgv(slot.context, a.size(), a.data(), n.data()) == REDIS_OK;
        }
        if (ok)
            for (std::size_t i = 0; i < commands.size(); ++i)
            {
                void *raw = nullptr;
                if (redisGetReply(slot.context, &raw) != REDIS_OK || !raw)
                {
                    ok = false;
                    break;
                }
                auto *r = static_cast<redisReply *>(raw);
                replies.push_back(r);
                if (r->type == REDIS_REPLY_ERROR)
                    ok = false;
            }
    }
    catch (...)
    {
        ok = false;
    }
    auto us = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
    operation_us_ += us;
    commands_ += commands.size();
    Sample(us, false);
    if (!ok || replies.size() != commands.size())
    {
        for (auto *r : replies)
            freeReplyObject(r);
        replies.clear();
        ++errors_;
        error = "REDIS_UNAVAILABLE";
        if (slot.context)
        {
            redisFree(slot.context);
            slot.context = nullptr;
        }
    }
    return replies;
}
redisReply *RedisPool::Command(const std::vector<std::string> &args, std::string &error)
{
    auto r = Pipeline({args}, error);
    return r.empty() ? nullptr : r.front();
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
                        {"redis_operation_seconds_sum", operation_us_.load() / 1e6},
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
