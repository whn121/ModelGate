#pragma once
#include "HttpRequest.h"
#include "HttpResponse.h"
#include "ModelGateConfig.h"
#include "Persistence.h"
#include "ThreadPool/WorkThreadPool.h"
#include "TrafficController.h"
#include "UpstreamRegistry.h"
#include <condition_variable>
#include <deque>
#include <memory>
#include <thread>
namespace modelgate
{
class ModelGateService
{
  public:
    using Sink = std::function<bool(const std::string &)>;
    explicit ModelGateService(ModelGateConfig);
    ~ModelGateService();
    void StartHealthChecks();
    void Stop();
    void BeginStop()
    {
        stopping_ = true;
        wake_.notify_all();
    }
    void Process(
        const HttpRequest &, Sink, std::function<void()> done,
        std::function<bool()> alive = [] { return true; });
    HttpResponse Handle(const HttpRequest &); // synchronous embedding entry using the same processor
  private:
    struct Snapshot
    {
        ModelGateConfig config;
        std::shared_ptr<UpstreamRegistry> router;
        long long version;
    };
    std::shared_ptr<Snapshot> snapshot_;
    ModelGateConfig initial_;
    TrafficController traffic_;
    Persistence persistence_;
    WorkThreadPool stream_pool_;
    std::atomic<bool> stopping_{false}, stopped_{false};
    std::thread health_thread_, lease_thread_;
    std::mutex wait_mutex_, admin_mutex_, metrics_mutex_, auth_mutex_;
    std::condition_variable wake_;
    long long auth_window_ = 0;
    int auth_failures_ = 0;
    std::deque<double> latencies_;
    std::map<long long, nlohmann::json> history_;
    std::atomic<long long> requests_{0}, success_{0}, failed_{0}, limited_{0}, cancelled_{0}, streams_{0},
        stream_active_{0}, upstream_requests_{0}, upstream_errors_{0}, active_{0}, audit_total_{0};
    std::atomic<long long> upstream_latency_us_{0};
    std::shared_ptr<Snapshot> SnapshotNow() const;
    void Publish(const ModelGateConfig &, long long);
    void HealthLoop();
    void LeaseLoop();
    bool Authenticate(const HttpRequest &, const ModelGateConfig &, nlohmann::json &agent);
    HttpResponse Admin(const HttpRequest &, const std::shared_ptr<Snapshot> &);
    void Execute(const std::shared_ptr<RequestContext> &, const std::shared_ptr<Snapshot> &,
                 const std::shared_ptr<Lease> &, std::string, Sink, std::function<void()>);
    void Finalize(const std::shared_ptr<RequestContext> &, const std::shared_ptr<Lease> &, int,
                  const std::string &);
    std::string MetricsText();
    HttpResponse Error(int, const std::string &) const;
};
} // namespace modelgate
