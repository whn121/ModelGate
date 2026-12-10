#pragma once
#include "ModelGateConfig.h"
#include "RedisPool.h"
#include "RequestContext.h"
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>
namespace modelgate
{
struct Lease
{
    std::string id;
    std::vector<std::string> scopes;
    long long window = 0, budget = 0;
    bool released = false;
    std::mutex mutex;
    std::weak_ptr<RequestContext> context;
};
class TrafficController
{
  public:
    explicit TrafficController(const ModelGateConfig &);
    ~TrafficController();
    bool Acquire(const std::shared_ptr<RequestContext> &, Limits, Limits, long long, std::shared_ptr<Lease> &,
                 std::string &, Limits global);
    void Release(const std::shared_ptr<Lease> &, long long actual = -1);
    void Renew();
    nlohmann::json Stats() const;

  private:
    ModelGateConfig config_;
    mutable std::mutex mutex_;
    RedisPool pool_;
    std::mutex renew_mutex_;
    struct Bucket
    {
        long long window = 0, rpm = 0, tpm = 0;
        std::map<std::string, long long> leases;
    };
    std::unordered_map<std::string, Bucket> local_;
    std::map<std::string, std::shared_ptr<Lease>> leases_;
    std::atomic<long long> rpm_limited_{0}, tpm_limited_{0}, concurrency_limited_{0}, renew_failed_{0},
        renew_skipped_{0};
};
} // namespace modelgate
