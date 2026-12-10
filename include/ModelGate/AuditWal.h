#pragma once
#include "ModelGateConfig.h"
#include <atomic>
#include <deque>
#include <mutex>
namespace modelgate
{
// All fsync/write work is performed by persistence threads, never an EventLoop.
class AuditWal
{
  public:
    struct Record
    {
        std::uint64_t sequence;
        nlohmann::json data;
    };
    explicit AuditWal(ModelGateConfig::Wal);
    ~AuditWal();
    bool Append(const std::vector<nlohmann::json> &); // true only after fdatasync
    std::vector<Record> Read(std::size_t);
    void Commit(std::uint64_t); // called only after MySQL transaction COMMIT
    nlohmann::json Stats() const;

  private:
    struct Index
    {
        std::uint64_t sequence, segment, offset;
        std::uint32_t length;
    };
    struct Segment
    {
        std::uint64_t id, size, last;
    };
    void Scan();
    void Rotate();
    void Cleanup();
    void SyncDirectory();
    ModelGateConfig::Wal config_;
    mutable std::mutex mutex_;
    bool faulted_ = false;
    int lock_fd_ = -1, fd_ = -1, dir_fd_ = -1;
    std::deque<Index> records_;
    std::deque<Segment> segments_;
    std::uint64_t checkpoint_ = 0, next_ = 1, bytes_ = 0, durable_ = 0;
    std::atomic<long long> appended_{0}, recovered_{0}, truncated_{0}, errors_{0}, full_{0}, synced_{0};
};
} // namespace modelgate
