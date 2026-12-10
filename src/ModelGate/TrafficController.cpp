#include "TrafficController.h"
#include <algorithm>
#include <cstdlib>
namespace modelgate
{
namespace
{
// KEYS: unique lease key, followed by counter/zset pairs. All share one Redis Cluster hash tag.
const std::string acquire_script = R"lua(
local tm=redis.call('TIME'); local now=tm[1]*1000+math.floor(tm[2]/1000); local win=math.floor(now/60000)
local ttl=tonumber(ARGV[2]); local budget=tonumber(ARGV[3]); local id=ARGV[1]
if redis.call('EXISTS',KEYS[1])==1 then return {'DUPLICATE_LEASE',win} end
for i=2,#KEYS,2 do
  redis.call('ZREMRANGEBYSCORE',KEYS[i+1],'-inf',now)
  local j=4+((i-2)/2)*3
  local rpm=tonumber(ARGV[j]);local tpm=tonumber(ARGV[j+1]);local conc=tonumber(ARGV[j+2])
  local count=tonumber(redis.call('HGET',KEYS[i],win..':rpm') or '0')
  local tokens=tonumber(redis.call('HGET',KEYS[i],win..':tpm') or '0')
  if rpm>0 and count+1>rpm then return {'RPM_LIMIT',win} end
  if tpm>0 and tokens+budget>tpm then return {'TPM_LIMIT',win} end
  if conc>0 and redis.call('ZCARD',KEYS[i+1])>=conc then return {'CONCURRENCY_LIMIT',win} end
end
for i=2,#KEYS,2 do
  redis.call('HDEL',KEYS[i],(win-2)..':rpm',(win-2)..':tpm')
  redis.call('HINCRBY',KEYS[i],win..':rpm',1);redis.call('HINCRBY',KEYS[i],win..':tpm',budget)
  redis.call('PEXPIRE',KEYS[i],180000)
  redis.call('ZADD',KEYS[i+1],now+ttl,id);redis.call('PEXPIRE',KEYS[i+1],ttl*2)
end
redis.call('SET',KEYS[1],id,'PX',ttl)
return {'OK',win}
)lua";
const std::string release_script = R"lua(
if redis.call('GET',KEYS[1])~=ARGV[1] then return 0 end
redis.call('DEL',KEYS[1])
for i=2,#KEYS,2 do
 redis.call('ZREM',KEYS[i+1],ARGV[1])
 if redis.call('EXISTS',KEYS[i])==1 then redis.call('HINCRBY',KEYS[i],ARGV[2]..':tpm',ARGV[3]) end
end
return 1
)lua";
const std::string renew_script = R"lua(
local tm=redis.call('TIME');local now=tm[1]*1000+math.floor(tm[2]/1000)
if redis.call('GET',KEYS[1])~=ARGV[1] then return 0 end
for i=2,#KEYS do local v=redis.call('ZSCORE',KEYS[i],ARGV[1]); if not v or tonumber(v)<=now then return 0 end end
redis.call('PEXPIRE',KEYS[1],ARGV[2])
for i=2,#KEYS do redis.call('ZADD',KEYS[i],now+tonumber(ARGV[2]),ARGV[1]);redis.call('PEXPIRE',KEYS[i],tonumber(ARGV[2])*2) end
return 1
)lua";
} // namespace
TrafficController::TrafficController(const ModelGateConfig &c) : config_(c), pool_(c.redis) {}
TrafficController::~TrafficController() = default;
bool TrafficController::Acquire(const std::shared_ptr<RequestContext> &ctx, Limits agent, Limits model,
                                long long budget, std::shared_ptr<Lease> &out, std::string &error,
                                Limits global)
{
    auto l = std::make_shared<Lease>();
    l->id = ctx->request_id;
    l->budget = budget;
    l->context = ctx;
    const std::string p = config_.redis.prefix + ":{quota}:";
    l->scopes = {p + "global", p + "agent:" + Digest(ctx->agent_id),
                 p + "model:" + Digest(ctx->agent_id + "\n" + ctx->model)};
    const std::vector<Limits> limits = {global, agent, model};
    if (config_.redis.enabled)
    {
        std::vector<std::string> args = {"EVAL", acquire_script, "7", p + "lease:" + l->id};
        for (const auto &s : l->scopes)
        {
            args.push_back(s + ":counts");
            args.push_back(s + ":leases");
        }
        args.insert(args.end(), {l->id, std::to_string(config_.redis.lease_ms), std::to_string(budget)});
        for (auto d : limits)
            args.insert(args.end(),
                        {std::to_string(d.rpm), std::to_string(d.tpm), std::to_string(d.concurrency)});
        auto *r = pool_.Command(args, error);
        if (!r && error.empty())
            error = "REDIS_UNAVAILABLE";
        else if (r)
        {
            if (r->type == REDIS_REPLY_ARRAY && r->elements == 2 && r->element[0]->str)
            {
                error = r->element[0]->str;
                l->window = r->element[1]->integer;
            }
            else
                error = "REDIS_UNAVAILABLE";
            freeReplyObject(r);
        }
        if (error != "OK")
        {
            if (error == "RPM_LIMIT")
                ++rpm_limited_;
            if (error == "TPM_LIMIT")
                ++tpm_limited_;
            if (error == "CONCURRENCY_LIMIT")
                ++concurrency_limited_;
            return false;
        }
    }
    else
    {
        std::lock_guard<std::mutex> g(mutex_);
        const long long now = UnixMillis();
        l->window = now / 60000;
        for (size_t i = 0; i < limits.size(); ++i)
        {
            auto &b = local_[l->scopes[i]];
            if (b.window != l->window)
            {
                b.window = l->window;
                b.rpm = b.tpm = 0;
            }
            for (auto it = b.leases.begin(); it != b.leases.end();)
            {
                if (it->second <= now)
                    it = b.leases.erase(it);
                else
                    ++it;
            }
            const auto d = limits[i];
            if (d.rpm > 0 && b.rpm + 1 > d.rpm)
            {
                error = "RPM_LIMIT";
                ++rpm_limited_;
                return false;
            }
            if (d.tpm > 0 && b.tpm + budget > d.tpm)
            {
                error = "TPM_LIMIT";
                ++tpm_limited_;
                return false;
            }
            if (d.concurrency > 0 && b.leases.size() >= static_cast<size_t>(d.concurrency))
            {
                error = "CONCURRENCY_LIMIT";
                ++concurrency_limited_;
                return false;
            }
        }
        for (const auto &s : l->scopes)
        {
            auto &b = local_[s];
            ++b.rpm;
            b.tpm += budget;
            b.leases[l->id] = now + config_.redis.lease_ms;
        }
    }
    {
        std::lock_guard<std::mutex> g(mutex_);
        leases_[l->id] = l;
    }
    out = l;
    error.clear();
    return true;
}
void TrafficController::Release(const std::shared_ptr<Lease> &l, long long actual)
{
    if (!l)
        return;
    std::lock_guard<std::mutex> lease_lock(l->mutex);
    if (l->released)
        return;
    l->released = true;
    {
        std::lock_guard<std::mutex> g(mutex_);
        leases_.erase(l->id);
    }
    const long long delta = actual < 0 ? 0 : actual - l->budget;
    if (config_.redis.enabled)
    {
        std::vector<std::string> a = {"EVAL", release_script, "7",
                                      config_.redis.prefix + ":{quota}:lease:" + l->id};
        for (const auto &s : l->scopes)
        {
            a.push_back(s + ":counts");
            a.push_back(s + ":leases");
        }
        a.insert(a.end(), {l->id, std::to_string(l->window), std::to_string(delta)});
        std::string error;
        auto *r = pool_.Command(a, error);
        if (r)
            freeReplyObject(r); // Unreleased remote leases expire; never fail open.
    }
    else
    {
        std::lock_guard<std::mutex> g(mutex_);
        for (const auto &s : l->scopes)
        {
            auto &b = local_[s];
            if (b.leases.erase(l->id) && b.window == l->window)
                b.tpm += delta;
        }
    }
}
void TrafficController::Renew()
{
    std::unique_lock<std::mutex> cycle(renew_mutex_, std::try_to_lock);
    if (!cycle.owns_lock())
        return;
    std::vector<std::shared_ptr<Lease>> snapshot;
    {
        std::lock_guard<std::mutex> g(mutex_);
        for (const auto &e : leases_)
            snapshot.push_back(e.second);
    }
    for (std::size_t offset = 0; offset < snapshot.size(); offset += config_.redis.renew_batch)
    {
        std::vector<std::unique_lock<std::mutex>> locks;
        std::vector<std::shared_ptr<Lease>> selected;
        std::vector<std::vector<std::string>> commands;
        for (std::size_t i = offset; i < std::min(snapshot.size(), offset + config_.redis.renew_batch); ++i)
        {
            auto l = snapshot[i];
            std::unique_lock<std::mutex> lock(l->mutex, std::try_to_lock);
            if (!lock.owns_lock())
            {
                ++renew_skipped_;
                continue;
            }
            if (l->released)
                continue;
            locks.push_back(std::move(lock));
            selected.push_back(l);
            std::vector<std::string> a = {"EVAL", renew_script, "4",
                                          config_.redis.prefix + ":{quota}:lease:" + l->id};
            for (const auto &scope : l->scopes)
                a.push_back(scope + ":leases");
            a.insert(a.end(), {l->id, std::to_string(config_.redis.lease_ms)});
            commands.push_back(std::move(a));
        }
        std::string error;
        std::vector<redisReply *> replies;
        if (config_.redis.enabled)
            replies = pool_.Pipeline(commands, error);
        for (std::size_t i = 0; i < selected.size(); ++i)
        {
            bool ok = true;
            auto &l = selected[i];
            if (config_.redis.enabled)
                ok =
                    i < replies.size() && replies[i]->type == REDIS_REPLY_INTEGER && replies[i]->integer == 1;
            else
            {
                std::lock_guard<std::mutex> g(mutex_);
                auto now = UnixMillis();
                for (const auto &scope : l->scopes)
                {
                    auto &leases = local_[scope].leases;
                    auto it = leases.find(l->id);
                    if (it == leases.end() || it->second <= now)
                        ok = false;
                }
                if (ok)
                    for (const auto &scope : l->scopes)
                        local_[scope].leases[l->id] = now + config_.redis.lease_ms;
            }
            if (!ok)
            {
                ++renew_failed_;
                if (auto c = l->context.lock())
                    c->cancelled = true;
            }
        }
        for (auto *r : replies)
            freeReplyObject(r);
    }
    if (!config_.redis.enabled)
    {
        std::lock_guard<std::mutex> g(mutex_);
        const auto now = UnixMillis();
        for (auto it = local_.begin(); it != local_.end();)
        {
            if (it->second.window < now / 60000 - 2 && it->second.leases.empty())
                it = local_.erase(it);
            else
                ++it;
        }
    }
}
nlohmann::json TrafficController::Stats() const
{
    auto j = pool_.Stats();
    std::lock_guard<std::mutex> g(mutex_);
    j["active_leases"] = leases_.size();
    j["rpm_limited_total"] = rpm_limited_.load();
    j["tpm_limited_total"] = tpm_limited_.load();
    j["concurrency_limited_total"] = concurrency_limited_.load();
    j["distributed"] = config_.redis.enabled;
    j["lease_renew_failed_total"] = renew_failed_.load();
    j["lease_renew_skipped_total"] = renew_skipped_.load();
    return j;
}
} // namespace modelgate
