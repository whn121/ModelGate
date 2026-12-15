#include "ModelGateService.h"

namespace modelgate
{
using json = nlohmann::json;

std::string ModelGateService::Bearer(const HttpRequest &r)
{
    auto a = r.header("authorization");
    return a.rfind("Bearer ", 0) == 0 && a.size() <= 512 ? a.substr(7) : "";
}
bool ModelGateService::Authenticate(const HttpRequest &r, const std::shared_ptr<Snapshot> &snapshot,
                                    json &agent, bool *source_limited)

{
    const auto &c = snapshot->config;
    if (!c.auth_enabled)
    {
        agent = {{"agent_id", "anonymous"}, {"models", json::array()}};
        return true;
    }
    const auto key = Bearer(r);
    const auto digest = Digest(key);
    const auto now = UnixMillis() / 1000;
    // Immutable index lookup keeps invalid-key work bounded; valid keys bypass source failure quarantine.
    const auto found = snapshot->key_index.find(digest);
    if (found != snapshot->key_index.end() && !key.empty())
    {
        const auto &a = snapshot->config.agents[found->second.first];
        const auto &k = a["keys"][found->second.second];
        if (SecureEqual(k.at("digest"), digest) && a.value("enabled", true) && k.value("enabled", true) &&
            (k.value("expires_at", 0LL) == 0 || k.value("expires_at", 0LL) > now))
        {
            agent = a;
            return true;
        }
    }
    {
        std::lock_guard<std::mutex> g(auth_mutex_);
        auto window = UnixMillis() / 60000;
        for (auto it = auth_sources_.begin(); it != auth_sources_.end();)
            if (it->second.window < window)
                it = auth_sources_.erase(it);
            else
                ++it;
        auto it = auth_sources_.find(r.peer_address);
        if (it == auth_sources_.end())
        {
            if (auth_sources_.size() >= static_cast<std::size_t>(c.auth_source_capacity))
            {
                ++auth_source_overflow_;
                ++auth_rejected_;
                if (source_limited)
                    *source_limited = true;
                return false;
            }
            it = auth_sources_.emplace(r.peer_address, AuthSource{window, 0}).first;
        }
        if (it->second.failures >= c.auth_failures_per_minute)
        {
            ++auth_rejected_;
            if (source_limited)
                *source_limited = true;
        }
        else
            ++it->second.failures;
    }
    return false;
}
} // namespace modelgate
