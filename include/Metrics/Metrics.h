#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <string>

struct Metrics
{
    // Maximum observed queued bytes on a single connection.
    static std::atomic<uint64_t> conn_max_send_queue_bytes;
    // Non-I/O sendRaw chunks whose output-budget predicate was not ready before waiting.
    static std::atomic<uint64_t> conn_send_budget_waits;
};

// Fixed, lifetime histogram. Buckets are disjoint internally, cumulative on export.
// Snapshots of separate atomics are approximate during concurrent observations.
class DurationMetric
{
  public:
    void Observe(double seconds);
    std::string Text(const std::string &name, const std::string &labels = "") const;

  private:
    static constexpr std::array<double, 12> bounds_{
        {.0001, .0005, .001, .005, .01, .025, .05, .1, .25, .5, 1, 5}};
    std::array<std::atomic<uint64_t>, 13> buckets_{};
    std::atomic<uint64_t> microseconds_{0};
};
