#include "UpstreamRegistry.h"
#include <algorithm>
namespace modelgate
{
UpstreamRegistry::UpstreamRegistry(std::vector<UpstreamConfig> u, int f, int ms, int p)
    : failure_limit_(f), open_ms_(ms), probes_(p)
{
    for (auto &v : u)
    {
        Entry e;
        e.config = std::move(v);
        upstreams_.push_back(std::move(e));
    }
}
std::optional<UpstreamConfig> UpstreamRegistry::Pick(const std::string &model,
                                                     const std::vector<std::string> &exclude)
{
    std::lock_guard<std::mutex> g(mutex_);
    Entry *chosen = nullptr;
    long long total_weight = 0;
    const auto now = std::chrono::steady_clock::now();
    for (size_t i = 0; i < upstreams_.size(); ++i)
    {
        auto &e = upstreams_[i];
        if (e.config.model != model || std::find(exclude.begin(), exclude.end(), e.config.name) != exclude.end())
            continue;
        if (!e.config.enabled || !e.healthy)
        {
            e.route_credit = 0;
            continue;
        }
        if (e.circuit == Entry::OPEN)
        {
            if (now - e.opened < std::chrono::milliseconds(open_ms_))
                continue;
            e.circuit = Entry::HALF_OPEN;
            e.half_active = 0;
        }
        if (e.circuit == Entry::HALF_OPEN && e.half_active >= probes_)
            continue;
        // Retries use the best remaining weight without changing first-attempt distribution.
        if (exclude.empty())
        {
            e.route_credit += e.config.weight;
            total_weight += e.config.weight;
        }
        if (!chosen || (exclude.empty() ? e.route_credit > chosen->route_credit
                                        : e.config.weight > chosen->config.weight))
            chosen = &e;
    }
    if (!chosen)
        return std::nullopt;
    chosen->route_credit -= total_weight;
    if (chosen->circuit == Entry::HALF_OPEN)
        ++chosen->half_active;
    auto config = chosen->config;
    config.circuit_epoch = chosen->epoch;
    return config;
}
bool UpstreamRegistry::HasModel(const std::string &m) const
{
    std::lock_guard<std::mutex> g(mutex_);
    for (const auto &e : upstreams_)
        if (e.config.enabled && e.config.model == m)
            return true;
    return false;
}
std::vector<std::string> UpstreamRegistry::Models() const
{
    std::lock_guard<std::mutex> g(mutex_);
    std::vector<std::string> r;
    for (const auto &e : upstreams_)
        if (e.config.enabled && std::find(r.begin(), r.end(), e.config.model) == r.end())
            r.push_back(e.config.model);
    return r;
}
size_t UpstreamRegistry::HealthyCount() const
{
    std::lock_guard<std::mutex> g(mutex_);
    size_t n = 0;
    for (const auto &e : upstreams_)
        if (e.config.enabled && e.healthy && e.circuit != Entry::OPEN)
            ++n;
    return n;
}
void UpstreamRegistry::MarkHealthy(const std::string &name, bool ok)
{
    std::lock_guard<std::mutex> g(mutex_);
    for (auto &e : upstreams_)
        if (e.config.name == name)
            e.healthy = ok;
}
void UpstreamRegistry::Report(const std::string &name, bool failed, std::uint64_t epoch, bool neutral)
{
    std::lock_guard<std::mutex> g(mutex_);
    for (auto &e : upstreams_)
        if (e.config.name == name)
        {
            if (epoch != e.epoch)
                return;
            if (e.half_active > 0)
                --e.half_active;
            if (neutral)
                return;
            if (failed)
            {
                if (++e.failures >= failure_limit_ || e.circuit == Entry::HALF_OPEN)
                {
                    e.circuit = Entry::OPEN;
                    e.route_credit = 0;
                    ++e.epoch;
                    e.opened = std::chrono::steady_clock::now();
                }
            }
            else if (e.circuit != Entry::OPEN)
            {
                e.failures = 0;
                e.circuit = Entry::CLOSED;
            }
        }
}
nlohmann::json UpstreamRegistry::Status() const
{
    std::lock_guard<std::mutex> g(mutex_);
    auto a = nlohmann::json::array();
    for (const auto &e : upstreams_)
        a.push_back({{"name", e.config.name},
                     {"model", e.config.model},
                     {"served_model", e.config.served_model},
                     {"weight", e.config.weight},
                     {"enabled", e.config.enabled},
                     {"healthy", e.healthy},
                     {"circuit", e.circuit == Entry::CLOSED ? "CLOSED"
                                 : e.circuit == Entry::OPEN ? "OPEN"
                                                            : "HALF_OPEN"},
                     {"failures", e.failures},
                     {"half_open_active", e.half_active}});
    return a;
}
} // namespace modelgate
