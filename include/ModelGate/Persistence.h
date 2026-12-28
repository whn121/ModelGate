#pragma once
#include "AuditWal.h"
#include "Metrics/Metrics.h"
#include "ModelGateConfig.h"
#include <array>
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
    enum class ClaimState { Owner, Conflict, Processing, Completed, Unknown, Unavailable };
    ClaimState ClaimClientRequest(const RequestContext &, const std::string &endpoint,
                                  const std::string &key_hash, const std::string &fingerprint,
                                  std::string &original_id);
    bool MarkClientRefused(const std::string &request_id);
    bool BeginUsageAttempt(RequestContext &, const std::string &upstream, int attempt, long long reserved);
    nlohmann::json UsageSummary(const std::string &upstream, long long from, long long to);
    struct Intent
    {
        RequestContext *ctx;
        std::string upstream;
        long long reserved;
        bool confirmed = false;
    };
    void BeginIntents(Intent **rows, std::size_t count);
    void ObserveIntent(std::chrono::steady_clock::time_point start, bool confirmed)
    {
        ledger_latency_.Observe(std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
        if (!confirmed)
            ++ledger_failed_;
    }
    void Enqueue(nlohmann::json);
    void Stop();
    nlohmann::json Stats() const;
    std::string MetricsText() const
    {
        return batch_latency_.Text("modelgate_mysql_batch_seconds") +
               ledger_latency_.Text("modelgate_usage_intent_seconds") +
               "# TYPE modelgate_usage_intent_pool_wait_seconds histogram\n" +
               ledger_wait_.Text("modelgate_usage_intent_pool_wait_seconds") +
               "# TYPE modelgate_usage_intent_db_seconds histogram\n" +
               ledger_db_.Text("modelgate_usage_intent_db_seconds") +
               "# TYPE modelgate_usage_intent_pool_in_use gauge\nmodelgate_usage_intent_pool_in_use " +
               std::to_string(ledger_in_use_.load()) + '\n' +
               "# TYPE modelgate_usage_intent_pool_timeouts_total counter\nmodelgate_usage_intent_pool_timeouts_total " +
               std::to_string(ledger_timeouts_.load()) + '\n' +
               "# TYPE modelgate_usage_intent_failed_total counter\nmodelgate_usage_intent_failed_total " +
               std::to_string(ledger_failed_.load()) + '\n';
    }

  private:
    using Rows = std::vector<std::vector<std::string>>;
    bool Connect(MYSQL *&);
    Rows Execute(MYSQL *&, const std::string &, const std::vector<std::string> & = {},
                 bool *duplicate = nullptr);
    void CleanupClaims();
    void Writer();
    void Spool();
    void WriteBatch(const std::vector<nlohmann::json> &);
    void DisconnectAudit();
    ModelGateConfig config_;
    MYSQL *control_ = nullptr;
    MYSQL *audit_ = nullptr;
    MYSQL *claims_ = nullptr;
    std::timed_mutex claims_mutex_;
    struct LedgerSlot
    {
        MYSQL *connection = nullptr;
        bool busy = false;
    };
    // Each checked-out connection has one owner; no SQL runs under the pool mutex.
    std::array<LedgerSlot, 4> ledger_slots_;
    std::mutex ledger_mutex_;
    std::condition_variable ledger_ready_;
    // Writer-owned, bounded prepared INSERT cache. Cleared before closing its connection.
    std::map<std::string, std::pair<MYSQL_STMT *, uint64_t>> audit_statements_;
    uint64_t statement_clock_ = 0;
    MYSQL *poll_ = nullptr;
    std::mutex poll_mutex_;
    std::unique_ptr<AuditWal> wal_;
    mutable std::mutex control_mutex_, queue_mutex_;
    std::condition_variable audit_ready_, wal_ready_;
    std::uint64_t wal_generation_ = 0; // guarded by queue_mutex_, incremented after a durable append
    std::deque<nlohmann::json> queue_;
    std::thread writer_, spooler_, cleaner_;
    std::condition_variable cleanup_ready_;
    DurationMetric batch_latency_, ledger_latency_, ledger_wait_, ledger_db_;
    std::atomic<long long> ledger_failed_{0}, ledger_in_use_{0}, ledger_timeouts_{0};
    std::size_t queue_peak_ = 0;
    bool spool_done_ = false;
    bool stopped_ = false;
    std::chrono::steady_clock::time_point stop_deadline_;
    std::atomic<long long> errors_{0}, written_{0}, failed_{0}, dropped_{0};
    std::atomic<long long> generated_{0}, enqueued_{0}, queue_full_{0}, after_stop_{0}, shutdown_dropped_{0},
        wal_dropped_{0}, retry_dropped_{0}, inflight_{0};
};
} // namespace modelgate
