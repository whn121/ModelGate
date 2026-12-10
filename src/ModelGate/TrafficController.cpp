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
TrafficController::TrafficController(const ModelGateConfig &c) : config_(c) {}
TrafficController::~TrafficController()
{
    if (redis_)
        redisFree(redis_);
}
bool TrafficController::Connect()
{
    if (redis_ && !redis_->err)
        return true;
    if (redis_)
        redisFree(redis_);
    timeval t{config_.redis.timeout_ms / 1000, (config_.redis.timeout_ms % 1000) * 1000};
    redis_ = redisConnectWithTimeout(config_.redis.host.c_str(), config_.redis.port, t);
    if (!redis_ || redis_->err)
        return false;
    redisSetTimeout(redis_, t);
    const auto pass = Env(config_.redis.password_env);
    if (!config_.redis.password_env.empty())
    {
        if (pass.empty())
            return false;
        auto *r = static_cast<redisReply *>(redisCommand(redis_, "AUTH %b", pass.data(), pass.size()));
        const bool ok = r && r->type != REDIS_REPLY_ERROR;
        if (r)
            freeReplyObject(r);
        if (!ok)
            return false;
    }
    auto *r = static_cast<redisReply *>(redisCommand(redis_, "SELECT %d", config_.redis.db));
    const bool ok = r && r->type != REDIS_REPLY_ERROR;
    if (r)
        freeReplyObject(r);
    return ok;
}
redisReply *TrafficController::Command(const std::vector<std::string> &args)
{
    if (!Connect())
    {
        ++redis_errors_;
        if (redis_)
        {
            redisFree(redis_);
            redis_ = nullptr;
        }
        return nullptr;
    }
    std::vector<const char *> a;
    std::vector<size_t> n;
    for (const auto &s : args)
    {
        a.push_back(s.data());
        n.push_back(s.size());
    }
    auto *r = static_cast<redisReply *>(redisCommandArgv(redis_, a.size(), a.data(), n.data()));
    if (!r || r->type == REDIS_REPLY_ERROR)
    {
        ++redis_errors_;
        if (r)
            freeReplyObject(r);
        redisFree(redis_);
        redis_ = nullptr;
        return nullptr;
    }
    return r;
}
bool TrafficController::Acquire(const std::shared_ptr<RequestContext> &ctx, Limits agent, Limits model,
                                long long budget, std::shared_ptr<Lease> &out, std::string &error,
                                Limits global)
{
    std::lock_guard<std::mutex> g(mutex_);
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
        auto *r = Command(args);
        if (!r)
            error = "REDIS_UNAVAILABLE";
        else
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
    leases_[l->id] = l;
    out = l;
    error.clear();
    return true;
}
void TrafficController::Release(const std::shared_ptr<Lease> &l, long long actual)
{
    if (!l)
        return;
    std::lock_guard<std::mutex> g(mutex_);
    if (l->released)
        return;
    l->released = true;
    leases_.erase(l->id);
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
        auto *r = Command(a);
        if (r)
            freeReplyObject(r); // Unreleased remote leases expire; never fail open.
    }
    else
        for (const auto &s : l->scopes)
        {
            auto &b = local_[s];
            if (b.leases.erase(l->id) && b.window == l->window)
                b.tpm += delta;
        }
}
void TrafficController::Renew()
{
    std::lock_guard<std::mutex> g(mutex_);
    for (const auto &entry : leases_)
    {
        const auto &l = entry.second;
        bool ok = true;
        if (config_.redis.enabled)
        {
            std::vector<std::string> a = {"EVAL", renew_script, "4",
                                          config_.redis.prefix + ":{quota}:lease:" + l->id};
            for (const auto &s : l->scopes)
                a.push_back(s + ":leases");
            a.insert(a.end(), {l->id, std::to_string(config_.redis.lease_ms)});
            auto *r = Command(a);
            ok = r && r->type == REDIS_REPLY_INTEGER && r->integer == 1;
            if (r)
                freeReplyObject(r);
        }
        else
            for (const auto &s : l->scopes)
                local_[s].leases[l->id] = UnixMillis() + config_.redis.lease_ms;
        if (!ok)
            if (auto c = l->context.lock())
                c->cancelled = true;
    }
}
nlohmann::json TrafficController::Stats() const
{
    std::lock_guard<std::mutex> g(mutex_);
    return {{"redis_errors_total", redis_errors_},
            {"active_leases", leases_.size()},
            {"rpm_limited_total", rpm_limited_},
            {"tpm_limited_total", tpm_limited_},
            {"concurrency_limited_total", concurrency_limited_},
            {"distributed", config_.redis.enabled}};
}
} // namespace modelgate
