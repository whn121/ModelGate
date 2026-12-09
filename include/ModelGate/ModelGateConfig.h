#pragma once

#include <string>
#include <vector>

namespace modelgate
{
    struct UpstreamConfig
    {
        std::string name;
        std::string model;
        std::string base_url;
        std::string api_key_env;
        long timeout_ms = 60000;
        bool enabled = true;
    };

    struct ModelGateConfig
    {
        std::string listen_host = "127.0.0.1";
        int listen_port = 8080;
        int io_threads = 2;
        int work_threads = 4;
        int health_interval_ms = 3000;
        int rpm_limit = 0;
        int tpm_limit = 0;
        int max_concurrency = 0;
        std::vector<UpstreamConfig> upstreams;
    };

    bool LoadConfig(const std::string& path, ModelGateConfig& out, std::string& error);
    bool ValidateConfig(const ModelGateConfig& cfg, std::string& error);
}
