#pragma once
#include "DispatchQueue.h"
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
#include <unordered_map>
namespace modelgate
{
class AsyncUpstreamStreams;
struct UpstreamTimings;
class ModelGateService
{
  public:
    using Sink = std::function<bool(const std::string &)>;
    explicit ModelGateService(ModelGateConfig);
    ~ModelGateService();
    void StartHealthChecks();
    // Set before accepting requests; provider must outlive request processing.
    void SetPoolMetrics(std::function<std::string()> provider)
    {
        pool_metrics_ = std::move(provider);
    }

    void Stop();
    void BeginStop()
    {
        stopping_ = true;
        wake_.notify_all();
    }
    void Process(
        const HttpRequest &, Sink, std::function<void()> done,
        std::function<bool()> alive = [] { return true; },
        Sink try_sink = {}, std::function<void()> abort_output = {},
        std::function<void(const RequestContext &)> bind_output = {});
    HttpResponse Handle(const HttpRequest &); // synchronous embedding entry using the same processor
  private:
    struct Snapshot
    {
        ModelGateConfig config;
        std::shared_ptr<UpstreamRegistry> router;
        long long version;
        std::unordered_map<std::string, std::pair<std::size_t, std::size_t>> key_index;
    };
    std::shared_ptr<Snapshot> snapshot_;
    ModelGateConfig initial_;
    TrafficController traffic_;
    Persistence persistence_;
    // The pool owns admitted stream tasks and is destroyed before their counter.
    std::atomic<int> stream_admission_inflight_{0};
    std::atomic<unsigned long long> stream_admission_rejected_{0};
    std::atomic<int> batch_admission_inflight_{0};
    std::atomic<unsigned long long> batch_admission_rejected_{0}, batch_shared_rejected_{0};
    WorkThreadPool stream_pool_;
    std::unique_ptr<DispatchQueue> dispatch_;
    void Admit(const std::shared_ptr<RequestContext> &, const std::shared_ptr<Snapshot> &, nlohmann::json,
               Limits, Limits, long long, Sink, Sink, std::function<void()>, std::function<void()>);
    std::unique_ptr<WorkThreadPool> batch_pool_;
    struct AsyncStream;
    class AdmissionPermit;
    std::unique_ptr<AsyncUpstreamStreams> async_streams_;
    std::function<std::string()> pool_metrics_;
    DurationMetric queue_wait_, quota_acquire_, upstream_connect_, upstream_first_byte_, upstream_total_,
        upstream_first_body_, response_enqueue_, quota_release_;
    std::atomic<long long> latency_us_{0}, latency_count_{0};

    std::atomic<bool> stopping_{false}, stopped_{false};
    std::thread health_thread_, lease_thread_, config_thread_, load_thread_;
    std::mutex wait_mutex_, admin_mutex_, metrics_mutex_, auth_mutex_;
    std::condition_variable wake_;
    struct AuthSource
    {
        long long window = 0;
        int failures = 0;
    };
    std::map<std::string, AuthSource> auth_sources_;
    std::atomic<long long> auth_rejected_{0}, auth_source_overflow_{0};
    std::atomic<long long> config_sync_last_success_ms_{0}, config_sync_last_attempt_ms_{0},
        config_sync_errors_{0}, config_authoritative_version_{0}, config_propagation_ms_{0};
    std::mutex config_samples_mutex_;
    std::deque<long long> config_propagation_samples_;
    nlohmann::json SyncStats();
    std::deque<double> latencies_;
    std::map<long long, nlohmann::json> history_;
    std::atomic<long long> requests_{0}, success_{0}, failed_{0}, limited_{0}, cancelled_{0}, streams_{0},
        stream_active_{0}, upstream_requests_{0}, upstream_errors_{0}, active_{0}, audit_total_{0};
    std::atomic<long long> upstream_latency_us_{0}, upstream_completed_{0};
    std::atomic<long long> usage_requests_{0}, prompt_tokens_{0}, completion_tokens_{0}, total_tokens_{0};
    std::shared_ptr<Snapshot> SnapshotNow() const;
    void Publish(const ModelGateConfig &, long long);
    void HealthLoop();
    void LoadLoop();
    void LeaseLoop();
    void ConfigLoop();
    static std::string Bearer(const HttpRequest &);
    bool Authenticate(const HttpRequest &, const std::shared_ptr<Snapshot> &, nlohmann::json &agent,
                      bool *source_limited = nullptr);
    HttpResponse Admin(const HttpRequest &, const std::shared_ptr<Snapshot> &);
    void StartAsyncStream(const std::shared_ptr<RequestContext> &, const std::shared_ptr<Snapshot> &,
                          const std::shared_ptr<Lease> &, std::shared_ptr<AdmissionPermit>,
                          std::shared_ptr<AdmissionPermit>, std::string, Sink, Sink, std::function<void()>,
                          std::function<void()>);
    void Execute(const std::shared_ptr<RequestContext> &, const std::shared_ptr<Snapshot> &,
                 const std::shared_ptr<Lease> &, std::string, Sink, std::function<void()>,
                 const std::function<void()> &);
    bool StartAttempt(RequestContext &, const UpstreamConfig &, const Lease &);
    void FinishAttempt(RequestContext &, int status, bool not_sent, bool usage_final);
    void ObserveUpstream(const UpstreamTimings &, std::chrono::steady_clock::time_point start);
    void Finalize(const std::shared_ptr<RequestContext> &, const std::shared_ptr<Lease> &, int,
                  const std::string &);
    std::string MetricsText();
    HttpResponse Error(int, const std::string &, const std::string &retry_after = {}) const;
};
} // namespace modelgate
