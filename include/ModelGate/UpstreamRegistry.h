#pragma once

#include "ModelGateConfig.h"

#include <cstddef>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace modelgate
{
    class UpstreamRegistry
    {
    public:
        explicit UpstreamRegistry(std::vector<UpstreamConfig> upstreams);

        // Select a healthy enabled upstream for model, excluding names already tried.
        std::optional<UpstreamConfig> Pick(
            const std::string& model,
            const std::vector<std::string>& exclude = {});

        bool HasModel(const std::string& model) const;
        std::vector<UpstreamConfig> All() const;
        std::vector<std::string> Models() const;
        std::size_t Size() const;
        std::size_t HealthyCount() const;

        void MarkHealthy(const std::string& name, bool healthy);

    private:
        struct Entry
        {
            UpstreamConfig config;
            bool healthy = true;
        };

        std::vector<Entry> upstreams_;
        mutable std::mutex mutex_;
        std::size_t round_robin_ = 0;
    };
}
