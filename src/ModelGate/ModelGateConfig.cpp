#include "ModelGateConfig.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <set>
#include <string>

namespace modelgate
{
    using json = nlohmann::json;

    namespace
    {
        bool valid_url(const std::string& url)
        {
            const std::string http = "http://";
            const std::string https = "https://";
            std::string rest;
            if (url.rfind(http, 0) == 0) rest = url.substr(http.size());
            else if (url.rfind(https, 0) == 0) rest = url.substr(https.size());
            else return false;
            if (rest.empty() || rest.front() == '/') return false;
            if (std::any_of(rest.begin(), rest.end(), [](unsigned char c) {
                    return std::isspace(c) != 0;
                })) return false;
            return true;
        }
    }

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

            if (out.listen_host.empty())
            {
                error = "INVALID_LISTEN_HOST";
                return false;
            }
            if (out.io_threads < 1 || out.io_threads > 256 ||
                out.work_threads < 1 || out.work_threads > 256)
            {
                error = "INVALID_THREAD_COUNT";
                return false;
            }
            if (out.health_interval_ms < 200 || out.health_interval_ms > 3600000)
            {
                error = "INVALID_HEALTH_INTERVAL";
                return false;
            }
            if (out.rpm_limit < 0 || out.tpm_limit < 0 || out.max_concurrency < 0)
            {
                error = "INVALID_LIMIT";
                return false;
            }

            const auto& upstreams = root.at("upstreams");
            if (!upstreams.is_array() || upstreams.empty())
            {
                error = "NO_UPSTREAMS";
                return false;
            }
            out.upstreams.clear();
            std::set<std::string> names;
            for (const auto& item : upstreams)
            {
                UpstreamConfig u;
                u.name = item.at("name").get<std::string>();
                u.model = item.at("model").get<std::string>();
                u.base_url = item.at("base_url").get<std::string>();
                u.api_key_env = item.value("api_key_env", "");
                u.timeout_ms = item.value("timeout_ms", 60000);
                u.enabled = item.value("enabled", true);
                if (u.name.empty() || u.model.empty() || u.base_url.empty() ||
                    u.timeout_ms <= 0 || u.timeout_ms > 3600000)
                {
                    error = "INVALID_UPSTREAM";
                    return false;
                }
                if (!valid_url(u.base_url))
                {
                    error = "INVALID_UPSTREAM_URL";
                    return false;
                }
                if (!names.insert(u.name).second)
                {
                    error = "DUPLICATE_UPSTREAM_NAME";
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
