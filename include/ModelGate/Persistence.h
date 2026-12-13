#pragma once
#include "AuditWal.h"
#include "Metrics/Metrics.h"
#include "ModelGateConfig.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <mysql/mysql.h>
#include <thread>
namespace modelgate
{
struct RequestContext;
class Persistence
{
  public:
    explicit Persistence(const ModelGateConfig &);
    ~Persistence();
    nlohmann::json Load();
    nlohmann::json Poll();
    bool Save(const nlohmann::json &, long long expected, long long &version);
    nlohmann::json History(long long version);
    nlohmann::json Query(bool usage, long long from, long long to, int limit, int offset);
    bool BeginUsageAttempt(const RequestContext &, const std::string &upstream, int attempt, long long reserved);
    nlohmann::json UsageSummary(const std::string &upstream, long long from, long long to);
    void Enqueue(nlohmann::json);
    void Stop();
    nlohmann::json Stats() const;
    std::string MetricsText() const
    {
        return batch_latency_.Text("modelgate_mysql_batch_seconds") +
               ledger_latency_.Text("modelgate_usage_intent_seconds") +
               "# TYPE modelgate_usage_intent_failed_total counter\nmodelgate_usage_intent_failed_total " +
               std::to_string(ledger_failed_.load()) + '\n';
    }

  private:
    using Rows = std::vector<std::vector<std::string>>;
    bool Connect(MYSQL *&);
    Rows Execute(MYSQL *&, const std::string &, const std::vector<std::string> & = {});
    void Writer();
    void Spool();
    void WriteBatch(const std::vector<nlohmann::json> &);
    void DisconnectAudit();
    ModelGateConfig config_;
    MYSQL *control_ = nullptr;
    MYSQL *audit_ = nullptr;
    MYSQL *ledger_ = nullptr;
    std::timed_mutex ledger_mutex_;
    // Writer-owned, bounded prepared INSERT cache. Cleared before closing its connection.
    std::map<std::string, std::pair<MYSQL_STMT *, uint64_t>> audit_statements_;
    uint64_t statement_clock_ = 0;
    MYSQL *poll_ = nullptr;
    std::mutex poll_mutex_;
    std::unique_ptr<AuditWal> wal_;
    mutable std::mutex control_mutex_, queue_mutex_;
    std::condition_variable cv_;
    std::deque<nlohmann::json> queue_;
    std::thread writer_, spooler_;
    DurationMetric batch_latency_, ledger_latency_;
    std::atomic<long long> ledger_failed_{0};
    std::size_t queue_peak_ = 0;
    bool spool_done_ = false;
    bool stopped_ = false;
    std::chrono::steady_clock::time_point stop_deadline_;
    std::atomic<long long> errors_{0}, written_{0}, failed_{0}, dropped_{0};
    std::atomic<long long> generated_{0}, enqueued_{0}, queue_full_{0}, after_stop_{0}, shutdown_dropped_{0},
        wal_dropped_{0}, retry_dropped_{0}, inflight_{0};
};
} // namespace modelgate
