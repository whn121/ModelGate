#pragma once
#include "AuditWal.h"
#include "ModelGateConfig.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <mysql/mysql.h>
#include <thread>
namespace modelgate
{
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
    void Enqueue(nlohmann::json);
    void Stop();
    nlohmann::json Stats() const;

  private:
    using Rows = std::vector<std::vector<std::string>>;
    bool Connect(MYSQL *&);
    Rows Execute(MYSQL *&, const std::string &, const std::vector<std::string> & = {});
    void Writer();
    void Spool();
    void WriteBatch(const std::vector<nlohmann::json> &);
    ModelGateConfig config_;
    MYSQL *control_ = nullptr;
    MYSQL *audit_ = nullptr;
    MYSQL *poll_ = nullptr;
    std::mutex poll_mutex_;
    std::unique_ptr<AuditWal> wal_;
    mutable std::mutex control_mutex_, queue_mutex_;
    std::condition_variable cv_;
    std::deque<nlohmann::json> queue_;
    std::thread writer_, spooler_;
    bool spool_done_ = false;
    bool stopped_ = false;
    std::chrono::steady_clock::time_point stop_deadline_;
    std::atomic<long long> errors_{0}, written_{0}, failed_{0}, dropped_{0};
};
} // namespace modelgate
