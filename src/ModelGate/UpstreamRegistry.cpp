#include "UpstreamRegistry.h"
#include <algorithm>
namespace modelgate
{
namespace
{
// Even tokens identify a circuit generation. Each odd token identifies one
// probe reservation so it can be returned exactly once across generations.
constexpr std::uint64_t kProbeBit = 1;
}

UpstreamRegistry::UpstreamRegistry(std::vector<UpstreamConfig> u, int f, int ms, int p, int load_stale_ms)
    : failure_limit_(f), open_ms_(ms), probes_(p), load_stale_ms_(load_stale_ms)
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
    Entry *weighted = nullptr, *least = nullptr, *probe = nullptr;
    double least_score = 0;
    bool all_fresh = load_stale_ms_ > 0;
    long long total_weight = 0;
    const auto now = std::chrono::steady_clock::now();
    for (auto &e : upstreams_)
    {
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
        }
        if (e.circuit == Entry::HALF_OPEN)
        {
            if (static_cast<int>(e.probe_epochs.size()) >= probes_)
                continue;
            // Least-load rankings can starve a half-open node. Rotate eligible
            // recovery probes by last dispatch time, breaking ties in config order.
            if (load_stale_ms_ > 0 && (!probe || e.last_probe < probe->last_probe))
                probe = &e;
        }
        // Retries use the best remaining weight without changing first-attempt distribution.
        if (exclude.empty())
        {
            e.route_credit += e.config.weight;
            total_weight += e.config.weight;
        }
        const auto priority = [&](const Entry &entry)
        { return exclude.empty() ? entry.route_credit : static_cast<long long>(entry.config.weight); };
        if (!weighted || priority(e) > priority(*weighted))
            weighted = &e;
        if (!all_fresh)
            continue;
        if (!e.load || now - e.load->sampled_at >= std::chrono::milliseconds(load_stale_ms_))
        {
            all_fresh = false;
            continue;
        }
        const auto &load = *e.load;
        const double score =
            (static_cast<double>(load.deferred) + load.processing + e.picks_since_sample) / load.slots +
            load.context_fraction;
        if (!least || score < least_score || (score == least_score && priority(e) > priority(*least)))
        {
            least = &e;
            least_score = score;
        }
    }
    if (!weighted)
        return std::nullopt;
    // Advance the weighted schedule on every first attempt so a fallback is immediately usable.
    weighted->route_credit -= total_weight;
    auto *chosen = probe ? probe : (all_fresh ? least : weighted);
    if (load_stale_ms_ > 0)
    {
        if (!probe)
            ++(all_fresh ? least_load_picks_ : weighted_fallback_picks_);
        if (chosen->load && chosen->picks_since_sample < 1000000)
            ++chosen->picks_since_sample;
    }
    auto config = chosen->config;
    config.circuit_epoch = chosen->epoch;
    if (chosen->circuit == Entry::HALF_OPEN)
    {
        config.circuit_epoch = chosen->next_probe;
        chosen->probe_epochs.emplace(config.circuit_epoch, chosen->epoch);
        chosen->next_probe += 2;
        if (probe)
            chosen->last_probe = ++recovery_probe_picks_;
    }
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
        {
            if (e.healthy != ok)
            {
                e.epoch += 2;
                ++e.load_epoch;
                e.load.reset();
                e.healthy = ok;
            }
        }
}
void UpstreamRegistry::Report(const std::string &name, bool failed, std::uint64_t epoch, bool neutral)
{
    std::lock_guard<std::mutex> g(mutex_);
    for (auto &e : upstreams_)
        if (e.config.name == name)
        {
            if (epoch & kProbeBit)
            {
                const auto reservation = e.probe_epochs.find(epoch);
                if (reservation == e.probe_epochs.end())
                    return;
                epoch = reservation->second;
                e.probe_epochs.erase(reservation);
            }
            if (epoch != e.epoch || neutral)
                return;
            if (failed)
            {
                if (++e.failures >= failure_limit_ || e.circuit == Entry::HALF_OPEN)
                {
                    e.circuit = Entry::OPEN;
                    e.route_credit = 0;
                    e.epoch += 2;
                    ++e.load_epoch;
                    e.load.reset();
                    e.opened = std::chrono::steady_clock::now();
                }
            }
            else if (e.circuit != Entry::OPEN)
            {
                e.failures = 0;
                if (e.circuit == Entry::HALF_OPEN)
                {
                    e.epoch += 2;
                    ++e.load_epoch;
                    e.load.reset();
                    e.circuit = Entry::CLOSED;
                }
            }
        }
}
std::uint64_t UpstreamRegistry::LoadEpoch(const std::string &name) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto &e : upstreams_)
        if (e.config.name == name)
            return e.load_epoch;
    return 0;
}
void UpstreamRegistry::UpdateLoad(const std::string &name, const LlamaLoadSample &sample, std::uint64_t load_epoch)
{
    if (sample.slots == 0)
        return;
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto &e : upstreams_)
        if (e.config.name == name && e.healthy && e.circuit == Entry::CLOSED && e.load_epoch == load_epoch &&
            (!e.load || e.load->sampled_at < sample.sampled_at))
        {
            e.load = sample;
            e.picks_since_sample = 0;
        }
}
std::string UpstreamRegistry::RoutingMetrics() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return "# TYPE modelgate_routing_least_load_picks_total counter\n"
           "modelgate_routing_least_load_picks_total " + std::to_string(least_load_picks_) +
           "\n# TYPE modelgate_routing_weighted_fallback_picks_total counter\n"
           "modelgate_routing_weighted_fallback_picks_total " + std::to_string(weighted_fallback_picks_) +
           "\n# TYPE modelgate_routing_recovery_probe_picks_total counter\n"
           "modelgate_routing_recovery_probe_picks_total " + std::to_string(recovery_probe_picks_) + "\n";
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
                     {"half_open_active", e.probe_epochs.size()}});
    return a;
}
} // namespace modelgate
