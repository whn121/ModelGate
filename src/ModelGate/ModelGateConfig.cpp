#include "ModelGateConfig.h"

#include <nlohmann/json.hpp>

#include <fstream>
#include <string>

namespace modelgate
{
    using json = nlohmann::json;

    bool LoadConfig(const std::string& path, ModelGateConfig& out, std::string& error)
    {
        try
        {
            std::ifstream in(path);
            if (!in) { error = "CONFIG_NOT_FOUND"; return false; }
            json root;
            in >> root;
            if (!root.is_object()) { error = "CONFIG_NOT_OBJECT"; return false; }

            const auto& listen = root.at("listen");
            out.listen_host = listen.value("host", out.listen_host);
            out.listen_port = listen.value("port", out.listen_port);
            out.io_threads = listen.value("io_threads", out.io_threads);
            out.work_threads = listen.value("work_threads", out.work_threads);
            out.health_interval_ms = listen.value("health_interval_ms", out.health_interval_ms);
            out.rpm_limit = listen.value("rpm_limit", out.rpm_limit);
            out.tpm_limit = listen.value("tpm_limit", out.tpm_limit);
            out.max_concurrency = listen.value("max_concurrency", out.max_concurrency);
            if (out.health_interval_ms < 200) out.health_interval_ms = 200;
            if (out.rpm_limit < 0) out.rpm_limit = 0;
            if (out.tpm_limit < 0) out.tpm_limit = 0;
            if (out.max_concurrency < 0) out.max_concurrency = 0;

            const auto& upstreams = root.at("upstreams");
            if (!upstreams.is_array() || upstreams.empty())
            {
                error = "NO_UPSTREAMS";
                return false;
            }
            out.upstreams.clear();
            for (const auto& item : upstreams)
            {
                UpstreamConfig u;
                u.name = item.at("name").get<std::string>();
                u.model = item.at("model").get<std::string>();
                u.base_url = item.at("base_url").get<std::string>();
                u.api_key_env = item.value("api_key_env", "");
                u.timeout_ms = item.value("timeout_ms", 60000);
                u.enabled = item.value("enabled", true);
                if (u.name.empty() || u.model.empty() || u.base_url.empty() || u.timeout_ms <= 0)
                {
                    error = "INVALID_UPSTREAM";
                    return false;
                }
                out.upstreams.push_back(std::move(u));
            }
            if (out.listen_port <= 0 || out.listen_port > 65535)
            {
                error = "INVALID_LISTEN_PORT";
                return false;
            }
            return true;
        }
        catch (const std::exception& e)
        {
            error = std::string("CONFIG_PARSE_ERROR: ") + e.what();
            return false;
        }
    }
}
