#pragma once
#include "ModelGateConfig.h"
#include <atomic>
#include <condition_variable>
#include <deque>
#include <hiredis/hiredis.h>
#include <mutex>
namespace modelgate
{
// A slot owns a context. Its borrower alone may create/use/destroy that context.
class RedisPool
{
  public:
    using Deadline = std::chrono::steady_clock::time_point;
    explicit RedisPool(ModelGateConfig::Redis);
    ~RedisPool();
    redisReply *Command(const std::vector<std::string> &, std::string &error, Deadline = Deadline::max());
    // Ordered replies (including command errors); an incomplete exchange returns the received prefix.
    // The caller owns every returned reply. A nonempty error does not invalidate the prefix.
    std::vector<redisReply *> Pipeline(const std::vector<std::vector<std::string>> &, std::string &error,
                                       Deadline = Deadline::max());
    nlohmann::json Stats() const;

  private:
    struct Slot
    {
        redisContext *context = nullptr;
        bool busy = false;
    };
    std::size_t Borrow(std::string &, Deadline);
    void Return(std::size_t);
    bool Connect(Slot &, Deadline);
    void Sample(double, bool wait);
    ModelGateConfig::Redis config_;
    std::vector<Slot> slots_;
    mutable std::mutex mutex_, samples_mutex_;
    std::condition_variable available_;
    std::deque<double> waits_, operations_;
    std::atomic<long long> errors_{0}, timeouts_{0}, commands_{0}, wait_us_{0}, operation_us_{0},
        reconnects_{0}, wait_count_{0}, operation_count_{0};
};
} // namespace modelgate
