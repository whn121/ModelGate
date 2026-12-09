#include "UpstreamRegistry.h"

#include <algorithm>

namespace modelgate
{
    UpstreamRegistry::UpstreamRegistry(std::vector<UpstreamConfig> upstreams)
    {
        for (auto& u : upstreams)
            upstreams_.push_back(Entry{std::move(u), true});
    }

    std::optional<UpstreamConfig> UpstreamRegistry::Pick(
        const std::string& model,
        const std::vector<std::string>& exclude)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<std::size_t> candidates;
        for (std::size_t i = 0; i < upstreams_.size(); ++i)
        {
            const auto& e = upstreams_[i];
            if (!e.config.enabled || !e.healthy || e.config.model != model) continue;
            if (std::find(exclude.begin(), exclude.end(), e.config.name) != exclude.end()) continue;
            candidates.push_back(i);
        }
        if (candidates.empty()) return std::nullopt;
        const std::size_t chosen = candidates[round_robin_ % candidates.size()];
        ++round_robin_;
        return upstreams_[chosen].config;
    }

    bool UpstreamRegistry::HasModel(const std::string& model) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& e : upstreams_)
            if (e.config.enabled && e.config.model == model) return true;
        return false;
    }

    std::vector<UpstreamConfig> UpstreamRegistry::All() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<UpstreamConfig> out;
        for (const auto& e : upstreams_) out.push_back(e.config);
        return out;
    }

    std::vector<std::string> UpstreamRegistry::Models() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<std::string> models;
        for (const auto& e : upstreams_)
        {
            if (!e.config.enabled) continue;
            if (std::find(models.begin(), models.end(), e.config.model) == models.end())
                models.push_back(e.config.model);
        }
        return models;
    }

    std::size_t UpstreamRegistry::Size() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return upstreams_.size();
    }

    std::size_t UpstreamRegistry::HealthyCount() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        std::size_t n = 0;
        for (const auto& e : upstreams_)
            if (e.config.enabled && e.healthy) ++n;
        return n;
    }

    void UpstreamRegistry::MarkHealthy(const std::string& name, bool healthy)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& e : upstreams_)
        {
            if (e.config.name == name)
            {
                e.healthy = healthy;
                return;
            }
        }
    }
}
