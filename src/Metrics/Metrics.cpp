#include "Metrics/Metrics.h"

std::atomic<uint64_t> Metrics::conn_max_send_queue_bytes{0};
std::atomic<uint64_t> Metrics::conn_send_budget_waits{0};

#include <cmath>
#include <sstream>

void DurationMetric::Observe(double seconds)
{
    if (!std::isfinite(seconds) || seconds < 0)
        return;
    std::size_t index = 0;
    while (index < bounds_.size() && seconds > bounds_[index])
        ++index;
    microseconds_.fetch_add(static_cast<uint64_t>(seconds * 1e6), std::memory_order_relaxed);
    buckets_[index].fetch_add(1, std::memory_order_relaxed);
}
std::string DurationMetric::Text(const std::string &name, const std::string &labels) const
{
    std::ostringstream out;
    uint64_t count = 0;
    for (std::size_t i = 0; i < buckets_.size(); ++i)
    {
        count += buckets_[i].load(std::memory_order_relaxed);
        out << name << "_bucket{" << (labels.empty() ? "" : labels + ",") << "le=\"";
        if (i == bounds_.size())
            out << "+Inf";
        else
            out << bounds_[i];
        out << "\"} " << count << "\n";
    }
    const auto suffix = labels.empty() ? "" : "{" + labels + "}";
    out << name << "_sum" << suffix << " " << microseconds_.load(std::memory_order_relaxed) / 1e6 << "\n"
        << name << "_count" << suffix << " " << count << "\n";
    return out.str();
}
