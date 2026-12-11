#pragma once
#include "ModelGateConfig.h"
#include <chrono>
#include <mutex>
#include <optional>
namespace modelgate
{
class UpstreamRegistry
{
  public:
    explicit UpstreamRegistry(std::vector<UpstreamConfig>, int failures = 3, int open_ms = 5000,
                              int probes = 1);
    std::optional<UpstreamConfig> Pick(const std::string &, const std::vector<std::string> &exclude = {});
    bool HasModel(const std::string &) const;
    std::vector<UpstreamConfig> All() const;
    std::vector<std::string> Models() const;
    std::size_t Size() const;
    std::size_t HealthyCount() const;
    void MarkHealthy(const std::string &, bool);
    void Report(const std::string &, bool failure, std::uint64_t epoch = 0, bool neutral = false);
    nlohmann::json Status() const;

  private:
    struct Entry
    {
        UpstreamConfig config;
        bool healthy = true;
        int failures = 0, half_active = 0;
        std::uint64_t epoch = 0;
        enum
        {
            CLOSED,
            OPEN,
            HALF_OPEN
        } circuit = CLOSED;
        std::chrono::steady_clock::time_point opened;
    };
    std::vector<Entry> upstreams_;
    mutable std::mutex mutex_;
    std::size_t round_robin_ = 0;
    int failure_limit_, open_ms_, probes_;
};
} // namespace modelgate
