#pragma once
#include "ModelGateConfig.h"
#include "RequestContext.h"
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <thread>

namespace modelgate
{
// Before quota acquisition. A running slot covers retries and asynchronous settlement.
class DispatchQueue
{
  public:
    using Clock = RequestContext::Clock;
    struct Job
    {
        std::shared_ptr<RequestContext> ctx;
        Clock::time_point expires;
        std::function<void()> run, expire;
        Clock::time_point queued = Clock::now();
    };
    explicit DispatchQueue(ModelGateConfig::Dispatch);
    ~DispatchQueue();
    const char *Submit(Job);
    void Settle(const RequestContext &, long long actual);
    void Stop();
    std::string Metrics();

  private:
    struct Tenant
    {
        double served = 0, pending = 0;
        unsigned jobs = 0;
    };
    void Work(bool timer);
    void Drop(const std::string &);
    ModelGateConfig::Dispatch config_;
    std::mutex mutex_;
    std::condition_variable ready_;
    std::vector<std::thread> threads_;
    std::deque<Job> jobs_;
    std::map<std::string, Tenant> tenants_;
    bool stopped_ = false;
    int running_ = 0;
    long long selected_ = 0, settled_ = 0, expired_ = 0, rejected_ = 0, aged_ = 0, corrected_ = 0;
};
} // namespace modelgate
