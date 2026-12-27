#include "TrafficController.h"
#include <algorithm>
#include <cstdlib>
namespace modelgate
{
namespace
{
// Integer credits: one token is 60000 units; each elapsed millisecond refills limit units.
// Every key type/value is checked before quota writes. Lua is atomic, not rollback-on-error.
constexpr long long Scale = 60000, MaxCredit = 4503599627370496LL;
const std::string bucket_script = R"lua(
local scale=60000; local maxcredit=4503599627370496
local tm=redis.call('TIME'); local now=tm[1]*1000+math.floor(tm[2]/1000)
local function kind(key,expected)
 local t=redis.call('TYPE',key).ok; return t=='none' or t==expected
end
local function refill(value,rate,capacity,elapsed)
 if rate==0 then return 0 end
 if value>=capacity or elapsed>=math.ceil((capacity-value)/rate) then return capacity end
 return value+elapsed*rate
end
local function load(key,rpm,tpm,burst)
 local v=redis.call('HMGET',key,'r','t','at','rl','tl','fault')
 local oldr=tonumber(v[4] or '0'); local oldt=tonumber(v[5] or '0')
 local r=tonumber(v[1] or '0'); local t=tonumber(v[2] or '0');local at=tonumber(v[3] or now)
 if not r or not t or not at or not oldr or not oldt then return nil end
 if r~=math.floor(r) or t~=math.floor(t) or at~=math.floor(at) or oldr<0 or oldr>2147483647 or oldt<0 or oldt>2147483647 or math.abs(r)>maxcredit or math.abs(t)>maxcredit or at<0 or at>9007199254740991 then return nil end
 if v[6]=='1' then return nil end
 local stamp=math.max(now,at);local elapsed=stamp-at
 local rc=math.min(rpm,burst)*scale;local tc=tpm*scale
 r=oldr==0 and rc or refill(r,rpm,rc,elapsed)
 t=oldt==0 and tc or refill(t,tpm,tc,elapsed)
 return {r,t,stamp,rpm,tpm}
end
local function save(key,b,burst)
 redis.call('HSET',key,'r',string.format('%.0f',b[1]),'t',string.format('%.0f',b[2]),'at',b[3],'rl',b[4],'tl',b[5])
 local wait=60000
 if b[4]>0 then wait=math.max(wait,math.ceil((math.min(b[4],burst)*scale-b[1])/b[4])+60000) end
 if b[5]>0 then wait=math.max(wait,math.ceil((b[5]*scale-b[2])/b[5])+60000) end
 -- Expiry must not reset a frozen bucket before the server clock catches up.
 redis.call('PEXPIRE',key,wait+math.max(0,b[3]-now))
end
)lua";
const std::string acquire_script = bucket_script + R"lua(
local ttl=tonumber(ARGV[2]);local budget=tonumber(ARGV[3]);local id=ARGV[1];local burst=tonumber(ARGV[4])
if not kind(KEYS[1],'string') or not kind(KEYS[#KEYS],'string') then return {'QUOTA_STATE_ERROR',0} end
if redis.call('EXISTS',KEYS[1],KEYS[#KEYS])>0 then return {'DUPLICATE_LEASE',0} end
local buckets={}
for i=2,#KEYS-1,2 do
 if not kind(KEYS[i],'hash') or not kind(KEYS[i+1],'zset') then return {'QUOTA_STATE_ERROR',0} end
 local j=5+((i-2)/2)*3
 local rpm=tonumber(ARGV[j]);local tpm=tonumber(ARGV[j+1]);local conc=tonumber(ARGV[j+2])
 local b=load(KEYS[i],rpm,tpm,burst);if not b then return {'QUOTA_STATE_ERROR',0} end
 buckets[i]=b
 if rpm>0 and b[1]<scale then return {'RPM_LIMIT',0} end
 if tpm>0 and b[2]<budget*scale then
  return {#KEYS>8 and i==#KEYS-2 and 'BATCH_TPM_LIMIT' or 'TPM_LIMIT',0}
 end
 if conc>0 and redis.call('ZCOUNT',KEYS[i+1],'('..now,'+inf')>=conc then
  return {#KEYS>8 and i==#KEYS-2 and 'BATCH_SHARED_LIMIT' or 'CONCURRENCY_LIMIT',0}
 end
end
for i=2,#KEYS-1,2 do
 local b=buckets[i]
 if b[4]>0 then b[1]=b[1]-scale end
 if b[5]>0 then b[2]=b[2]-budget*scale end
 save(KEYS[i],b,burst)
 redis.call('ZREMRANGEBYSCORE',KEYS[i+1],'-inf',now)
 redis.call('ZADD',KEYS[i+1],now+ttl,id);redis.call('PEXPIRE',KEYS[i+1],ttl*2)
end
redis.call('SET',KEYS[1],id,'PX',ttl)
redis.call('SET',KEYS[#KEYS],id,'PX',math.max(60000,ttl))
return {'OK',0}
)lua";
const std::string release_script = bucket_script + R"lua(
if not kind(KEYS[1],'string') then return -1 end
if redis.call('GET',KEYS[1])~=ARGV[1] then return 0 end
local burst=tonumber(ARGV[2]);local delta=tonumber(ARGV[3]);local buckets={}
for i=2,#KEYS-1,2 do
 if not kind(KEYS[i],'hash') or not kind(KEYS[i+1],'zset') then return -1 end
 local rates=redis.call('HMGET',KEYS[i],'rl','tl')
 local b=load(KEYS[i],tonumber(rates[1] or '0'),tonumber(rates[2] or '0'),burst)
 if not b then return -1 end
 if b[5]>0 then b[2]=math.min(b[5]*scale,b[2]-delta*scale) end
 buckets[i]=b
end
redis.call('DEL',KEYS[1])
redis.call('SET',KEYS[#KEYS],ARGV[1],'PX',60000)
local result=1
for i=2,#KEYS-1,2 do
 redis.call('ZREM',KEYS[i+1],ARGV[1])
 local b=buckets[i]
 if b[2]<-maxcredit then
  redis.call('HSET',KEYS[i],'fault',1);redis.call('PERSIST',KEYS[i]);result=-1
 else save(KEYS[i],b,burst) end
end
return result
)lua";
const std::string renew_script = R"lua(
local tm=redis.call('TIME');local now=tm[1]*1000+math.floor(tm[2]/1000)
if redis.call('GET',KEYS[1])~=ARGV[1] then return 0 end
for i=2,#KEYS do if redis.call('TYPE',KEYS[i]).ok~='zset' then return 0 end; local v=redis.call('ZSCORE',KEYS[i],ARGV[1]); if not v or tonumber(v)<=now then return 0 end end
redis.call('PEXPIRE',KEYS[1],ARGV[2])
for i=2,#KEYS do redis.call('ZADD',KEYS[i],now+tonumber(ARGV[2]),ARGV[1]);redis.call('PEXPIRE',KEYS[i],tonumber(ARGV[2])*2) end
return 1
)lua";
} // namespace
TrafficController::TrafficController(const ModelGateConfig &c) : config_(c), pool_(c.redis) {}
TrafficController::~TrafficController() = default;
bool TrafficController::Acquire(const std::shared_ptr<RequestContext> &ctx, Limits agent, Limits model,
                                long long budget, std::shared_ptr<Lease> &out, std::string &error,
                                Limits global, bool *no_debit)
{
    // Deny by default, including exceptions surfaced as queue expiry by DispatchQueue.
    if (no_debit)
        *no_debit = false;
    auto refused = [&]
    {
        if (no_debit)
            *no_debit = true;
        return false;
    };
    if (budget < 0 || budget > 1000000000LL)
    {
        error = "INVALID_TOKEN_BUDGET";
        return refused();
    }
    auto l = std::make_shared<Lease>();
    l->id = ctx->request_id;
    l->budget = budget;
    l->context = ctx;
    const auto started = std::chrono::steady_clock::now();
    if (ctx->cancelled || started >= ctx->deadline)
    {
        error = "REDIS_DEADLINE";
        return refused();
    }
    l->valid_until = started + std::chrono::milliseconds(config_.redis.lease_ms);
    const auto until_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(l->valid_until.time_since_epoch()).count();
    const std::string p = config_.redis.prefix + ":{quota}:";
    l->scopes = {p + "global", p + "agent:" + Digest(ctx->agent_id),
                 p + "model:" + Digest(ctx->agent_id + "\n" + ctx->model)};
    std::vector<Limits> limits = {global, agent, model};
    if (ctx->batch && config_.batch_concurrency > 0)
    {
        l->scopes.push_back(p + "batch");
        limits.push_back(Limits{0, config_.batch_tpm_limit, config_.batch_concurrency});
    }
    const auto scope_keys = std::to_string(l->scopes.size() * 2 + 2);
    if (config_.redis.enabled)
    {
        {
            std::lock_guard<std::mutex> g(mutex_);
            const auto now = UnixMillis();
            if (leases_.count(l->id) || (seen_.count(l->id) && seen_[l->id] > now))
            {
                error = "DUPLICATE_LEASE";
                return false;
            }
            seen_[l->id] = now + 60000;
        }
        std::vector<std::string> args = {"EVAL", acquire_script, scope_keys, p + "lease:" + l->id};
        for (const auto &s : l->scopes)
        {
            args.push_back(s + ":bucket");
            args.push_back(s + ":leases");
        }
        args.push_back(p + "seen:" + l->id);
        args.insert(args.end(), {l->id, std::to_string(config_.redis.lease_ms), std::to_string(budget),
                                 std::to_string(config_.rpm_burst)});
        for (auto d : limits)
            args.insert(args.end(),
                        {std::to_string(d.rpm), std::to_string(d.tpm), std::to_string(d.concurrency)});
        const auto trace_start = ctx->TraceEnabled() ? RequestContext::Clock::now() : RequestContext::Clock::time_point{};
        auto *r = pool_.Command(args, error, ctx->deadline);
        if (ctx->TraceEnabled())
            ctx->Trace("redis_admission", 0, trace_start);
        if (no_debit && !r && error == "REDIS_POOL_EXHAUSTED") // Borrow failed before sending any command.
            *no_debit = true;
        if (!r && error.empty())
            error = "REDIS_UNAVAILABLE";
        else if (r)
        {
            if (r->type == REDIS_REPLY_ARRAY && r->elements == 2 && r->element[0]->str)
            {
                error = r->element[0]->str;
                // Only exact pre-write Lua replies prove no scope was charged.
                if (no_debit)
                {
                    if (r->element[0]->type != REDIS_REPLY_STRING || r->element[0]->len != error.size() ||
                        r->element[1]->type != REDIS_REPLY_INTEGER || r->element[1]->integer != 0)
                        error = "REDIS_UNAVAILABLE";
                    else if (error == "RPM_LIMIT" || error == "TPM_LIMIT" || error == "CONCURRENCY_LIMIT" ||
                             error == "BATCH_SHARED_LIMIT" || error == "BATCH_TPM_LIMIT")
                        *no_debit = true;
                }
            }
            else
                error = "REDIS_UNAVAILABLE";
            freeReplyObject(r);
        }
        if (error != "OK")
        {
            if (error == "RPM_LIMIT")
                ++rpm_limited_;
            if (error == "TPM_LIMIT" || error == "BATCH_TPM_LIMIT")
                ++tpm_limited_;
            if (error == "CONCURRENCY_LIMIT")
                ++concurrency_limited_;
            if (error == "QUOTA_STATE_ERROR")
                ++quota_faults_;
            {
                // Rejected admission does not own an ID. The remote live/seen key still
                // protects an unknown result if Redis executed but its reply was lost.
                std::lock_guard<std::mutex> g(mutex_);
                seen_.erase(l->id);
            }
            return false;
        }
    }
    else
    {
        std::lock_guard<std::mutex> g(mutex_);
        const long long now = UnixMillis();
        if (leases_.count(l->id) || (seen_.count(l->id) && seen_[l->id] > now))
        {
            error = "DUPLICATE_LEASE";
            return false;
        }
        for (size_t i = 0; i < limits.size(); ++i)
        {
            auto &b = local_[l->scopes[i]];
            const auto d = limits[i];
            const auto stamp = std::max(now, b.at);
            const auto elapsed = stamp - b.at;
            auto refill = [elapsed](long long value, int rate, long long capacity)
            {
                if (!rate)
                    return 0LL;
                if (value >= capacity || elapsed >= (capacity - value + rate - 1) / rate)
                    return capacity;
                return value + elapsed * rate;
            };
            b.rpm = b.rpm_limit == 0 ? std::min(d.rpm, config_.rpm_burst) * Scale
                                     : refill(b.rpm, d.rpm, std::min(d.rpm, config_.rpm_burst) * Scale);
            b.tpm = b.tpm_limit == 0 ? d.tpm * Scale : refill(b.tpm, d.tpm, d.tpm * Scale);
            b.at = stamp;
            b.rpm_limit = d.rpm;
            b.tpm_limit = d.tpm;
            if (b.faulted)
            {
                error = "QUOTA_STATE_ERROR";
                ++quota_faults_;
                return false;
            }
            for (auto it = b.leases.begin(); it != b.leases.end();)
            {
                if (it->second <= now)
                    it = b.leases.erase(it);
                else
                    ++it;
            }
            if (d.rpm > 0 && b.rpm < Scale)
            {
                error = "RPM_LIMIT";
                ++rpm_limited_;
                return refused();
            }
            if (d.tpm > 0 && b.tpm < budget * Scale)
            {
                error = limits.size() > 3 && i + 1 == limits.size() ? "BATCH_TPM_LIMIT" : "TPM_LIMIT";
                ++tpm_limited_;
                return refused();
            }
            if (d.concurrency > 0 && b.leases.size() >= static_cast<size_t>(d.concurrency))
            {
                error = limits.size() > 3 && i + 1 == limits.size() ? "BATCH_SHARED_LIMIT" : "CONCURRENCY_LIMIT";
                ++concurrency_limited_;
                return refused();
            }
        }
        for (const auto &s : l->scopes)
        {
            auto &b = local_[s];
            if (b.rpm_limit)
                b.rpm -= Scale;
            if (b.tpm_limit)
                b.tpm -= budget * Scale;
            b.leases[l->id] = now + config_.redis.lease_ms;
        }
        seen_[l->id] = now + std::max(60000, config_.redis.lease_ms);
        ctx->lease_until_ns = until_ns;
        leases_[l->id] = l;
    }
    if (config_.redis.enabled)
    {
        // Initialize the context before Renew can see the lease in its snapshot.
        std::lock_guard<std::mutex> g(mutex_);
        ctx->lease_until_ns = until_ns;
        leases_[l->id] = l;
    }
    out = l;
    error.clear();
    return true;
}
bool TrafficController::Release(const std::shared_ptr<Lease> &l, long long actual)
{
    if (!l)
        return false;
    std::lock_guard<std::mutex> lease_lock(l->mutex);
    if (l->released)
        return false;
    l->released = true;
    bool confirmed = actual >= 0 && actual <= 1000000000LL;
    {
        std::lock_guard<std::mutex> g(mutex_);
        leases_.erase(l->id);
    }
    const long long delta = actual < 0 || actual > 1000000000LL ? 0 : actual - l->budget;
    if (config_.redis.enabled)
    {
        std::vector<std::string> a = {"EVAL", release_script, std::to_string(l->scopes.size() * 2 + 2),
                                      config_.redis.prefix + ":{quota}:lease:" + l->id};
        for (const auto &s : l->scopes)
        {
            a.push_back(s + ":bucket");
            a.push_back(s + ":leases");
        }
        a.push_back(config_.redis.prefix + ":{quota}:seen:" + l->id);
        a.insert(a.end(), {l->id, std::to_string(config_.rpm_burst), std::to_string(delta)});
        std::string error;
        auto *r = pool_.Command(a, error);
        if (!r || r->type != REDIS_REPLY_INTEGER || r->integer < 0)
            ++release_failed_;
        else if (r->integer == 0)
            ++release_missing_; // No live lease observed; settlement was not confirmed.
        confirmed = confirmed && r && r->type == REDIS_REPLY_INTEGER && r->integer == 1;
        if (r)
            freeReplyObject(r);
    }
    else
    {
        std::lock_guard<std::mutex> g(mutex_);
        for (const auto &s : l->scopes)
        {
            auto &b = local_[s];
            auto it = b.leases.find(l->id);
            if (it != b.leases.end())
            {
                const bool valid =
                    it->second > UnixMillis() && std::chrono::steady_clock::now() < l->valid_until;
                confirmed = confirmed && valid && !b.faulted;
                b.leases.erase(it);
                if (valid && b.tpm_limit)
                {
                    const auto stamp = std::max(UnixMillis(), b.at);
                    const auto needed = b.tpm_limit * Scale - b.tpm;
                    if (stamp - b.at >= (needed + b.tpm_limit - 1) / b.tpm_limit)
                        b.tpm = b.tpm_limit * Scale;
                    else
                        b.tpm += (stamp - b.at) * b.tpm_limit;
                    // Keep the shared refill timestamp coherent for the RPM balance too.
                    b.rpm = std::min(std::min(b.rpm_limit, config_.rpm_burst) * Scale,
                                     b.rpm + std::min(stamp - b.at, 60000LL) * b.rpm_limit);
                    b.at = stamp;
                    b.tpm = std::min(b.tpm_limit * Scale, b.tpm - delta * Scale);
                    if (b.tpm < -MaxCredit)
                    {
                        confirmed = false;
                        b.faulted = true;
                        ++quota_faults_;
                    }
                }
            }
            else
                confirmed = false;
            seen_[l->id] = UnixMillis() + 60000;
        }
    }
    return confirmed;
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
            if (std::chrono::steady_clock::now() >= l->valid_until)
            {
                ++renew_failed_;
                if (auto c = l->context.lock())
                    c->cancelled = true;
                continue;
            }
            locks.push_back(std::move(lock));
            selected.push_back(l);
            std::vector<std::string> a = {"EVAL", renew_script, std::to_string(l->scopes.size() + 1),
                                          config_.redis.prefix + ":{quota}:lease:" + l->id};
            for (const auto &scope : l->scopes)
                a.push_back(scope + ":leases");
            a.insert(a.end(), {l->id, std::to_string(config_.redis.lease_ms)});
            commands.push_back(std::move(a));
        }
        std::string error;
        std::vector<redisReply *> replies;
        const auto renewal_start = std::chrono::steady_clock::now();
        if (config_.redis.enabled)
            replies = pool_.Pipeline(commands, error,
                                     renewal_start + std::chrono::milliseconds(config_.redis.lease_ms / 3));
        for (std::size_t i = 0; i < selected.size(); ++i)
        {
            bool ok = true;
            auto &l = selected[i];
            if (config_.redis.enabled)
            {
                // Trust only this lease's acknowledged renewal, even if another command failed.
                ok = i < replies.size() && replies[i]->type == REDIS_REPLY_INTEGER && replies[i]->integer == 1;
            }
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
            if (ok)
            {
                l->valid_until = renewal_start + std::chrono::milliseconds(config_.redis.lease_ms);
                if (auto c = l->context.lock())
                    c->lease_until_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                            l->valid_until.time_since_epoch())
                                            .count();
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
    {
        std::lock_guard<std::mutex> g(mutex_);
        const auto now = UnixMillis();
        for (auto it = seen_.begin(); it != seen_.end();)
            if (it->second <= now)
                it = seen_.erase(it);
            else
                ++it;
        for (auto it = local_.begin(); it != local_.end();)
        {
            if (!it->second.faulted && now - it->second.at > 60000 && it->second.leases.empty() &&
                (!it->second.tpm_limit || now - it->second.at >= (it->second.tpm_limit * Scale -
                                                                  it->second.tpm + it->second.tpm_limit - 1) /
                                                                     it->second.tpm_limit))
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
    j["lease_release_failed_total"] = release_failed_.load();
    j["lease_release_missing_total"] = release_missing_.load();
    j["quota_state_errors_total"] = quota_faults_.load();
    j["algorithm"] = "token_bucket";
    j["rpm_burst"] = config_.rpm_burst;
    j["batch_tpm_limit"] = config_.batch_tpm_limit;
    j["distributed"] = config_.redis.enabled;
    j["lease_renew_failed_total"] = renew_failed_.load();
    j["lease_renew_skipped_total"] = renew_skipped_.load();
    return j;
}
} // namespace modelgate
