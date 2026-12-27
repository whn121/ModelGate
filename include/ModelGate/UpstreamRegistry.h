#pragma once
#include "UpstreamClient.h"
#include <chrono>
#include <mutex>
#include <optional>
#include <unordered_map>
namespace modelgate
{
class UpstreamRegistry
{
  public:
    explicit UpstreamRegistry(std::vector<UpstreamConfig>, int failures = 3, int open_ms = 5000,
                              int probes = 1, int load_stale_ms = 0, ModelGateConfig::Routing = {});
    std::optional<UpstreamConfig> Pick(const std::string &, const std::vector<std::string> &exclude = {});
    bool HasModel(const std::string &) const;
    std::vector<std::string> Models() const;
    std::size_t HealthyCount() const;
    void MarkHealthy(const std::string &, bool);
    void Report(const std::string &, bool failure, std::uint64_t epoch = 0, bool neutral = false);
    std::uint64_t LoadEpoch(const std::string &) const;
    void UpdateLoad(const std::string &, const LlamaLoadSample &, std::uint64_t load_epoch);
    std::string RoutingMetrics() const;
    nlohmann::json Status() const;

  private:
    struct Entry
    {
        UpstreamConfig config;
        bool healthy = true;
        int failures = 0;
        std::uint64_t epoch = 0, load_epoch = 0, last_probe = 0;
        std::uint64_t next_probe = 1;
        std::unordered_map<std::uint64_t, std::uint64_t> probe_epochs;
        long long route_credit = 0;
        std::optional<LlamaLoadSample> load;
        unsigned picks_since_sample = 0;
        struct Reservation
        {
            std::uint64_t epoch;
            std::chrono::steady_clock::time_point picked;
        };
        std::unordered_map<std::uint64_t, Reservation> reservations;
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
    ModelGateConfig::Routing routing_;
    unsigned long long kv_picks_ = 0, proxy_picks_ = 0;
    int failure_limit_, open_ms_, probes_, load_stale_ms_;
    unsigned long long least_load_picks_ = 0, weighted_fallback_picks_ = 0;
    std::uint64_t recovery_probe_picks_ = 0;
};
} // namespace modelgate
