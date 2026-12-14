#include "ModelGateService.h"
#include "ConsoleAssets.h"
#include "Logger/AsyncLogger.h"
#include "Metrics/Metrics.h"
#include "UpstreamClient.h"
#include <algorithm>
#include <charconv>
#include <iomanip>
#include <sstream>
#include <stdexcept>
namespace modelgate
{
using json = nlohmann::json;
namespace
{
std::string UpstreamBody(const UpstreamConfig &upstream, const std::string &body)
{
    auto request = json::parse(body);
    request["model"] = upstream.served_model;
    return request.dump();
}
class AdmissionPermit
{
  public:
    AdmissionPermit(std::atomic<int> &used, int limit) : used_(used)
    {
        auto count = used_.load(std::memory_order_relaxed);
        while (count < limit)
        {
            if (used_.compare_exchange_weak(count, count + 1, std::memory_order_relaxed))
            {
                held_ = true;
                return;
            }
        }
    }
    ~AdmissionPermit()
    {
        if (held_)
            used_.fetch_sub(1, std::memory_order_relaxed);
    }
    AdmissionPermit(const AdmissionPermit &) = delete;
    AdmissionPermit &operator=(const AdmissionPermit &) = delete;
    bool Held() const { return held_; }

  private:
    std::atomic<int> &used_;
    bool held_ = false;
};

std::string Chunk(const std::string &s)
{
    char digits[2 * sizeof(std::size_t)];
    const auto converted = std::to_chars(digits, digits + sizeof digits, s.size(), 16);
    std::string out;
    out.reserve(static_cast<std::size_t>(converted.ptr - digits) + 4 + s.size());
    out.append(digits, converted.ptr);
    out += "\r\n";
    out += s;
    out += "\r\n";
    return out;
}
std::string CommitStream(RequestContext &ctx)
{
    // Attempting to emit headers is a no-retry boundary, even if the sink fails.
    ctx.response_committed = true;
    return "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream; "
           "charset=utf-8\r\nCache-Control: no-cache\r\nConnection: "
           "close\r\nTransfer-Encoding: chunked\r\nX-Request-Id: " + ctx.request_id +
           "\r\nX-ModelGate-Upstream: " + ctx.upstream_id + "\r\n\r\n";
}
bool RetryAttempt(RequestContext &ctx, const ModelGateConfig &cfg, std::size_t tried, bool safe,
                  int status, const std::string &retry_after)
{
    if (ctx.response_committed || tried >= static_cast<std::size_t>(cfg.retry_attempts) ||
        tried >= cfg.upstreams.size())
        return false;
    if (safe || (cfg.retry_http_errors && retry_after.empty() && (status == 429 || status >= 500)))
    {
        ctx.last_switch_reason = safe ? "connect_failure" : "http_error_opt_in";
        return true;
    }
    return false;
}
std::string Bearer(const HttpRequest &r)
{
    auto a = r.header("authorization");
    return a.rfind("Bearer ", 0) == 0 && a.size() <= 512 ? a.substr(7) : "";
}
json Dynamic(const ModelGateConfig &c)
{
    auto j = ConfigJson(c);
    return {{"agents", j["agents"]},
            {"models", j["models"]},
            {"upstreams", j["upstreams"]},
            {"agent_defaults", j["traffic"]["agent_defaults"]},
            {"rpm_limit", c.rpm_limit},
            {"tpm_limit", c.tpm_limit},
            {"max_concurrency", c.max_concurrency}};
}
ModelGateConfig Merge(const ModelGateConfig &c, const json &d)
{
    auto j = ConfigJson(c);
    for (auto key : {"agents", "models", "upstreams"})
        if (d.contains(key))
            j[key] = d[key];
    if (d.contains("agent_defaults"))
        j["traffic"]["agent_defaults"] = d["agent_defaults"];
    for (auto key : {"rpm_limit", "tpm_limit", "max_concurrency"})
        if (d.contains(key))
            j["listen"][key] = d[key];
    ModelGateConfig result;
    std::string error;
    if (!ParseConfig(j, result, error))
        throw std::invalid_argument(error);
    return result;
}
bool ModelEnabled(const ModelGateConfig &c, const std::string &model)
{
    for (const auto &m : c.models)
        if (m.at("name") == model)
            return m.value("enabled", true);
    return true;
}
json Redact(json j)
{
    if (j.is_object())
    {
        for (auto it = j.begin(); it != j.end(); ++it)
        {
            if (it.key() == "digest")
                it.value() = "[redacted]";
            else
                it.value() = Redact(it.value());
        }
    }
    else if (j.is_array())
        for (auto &e : j)
            e = Redact(e);
    return j;
}
std::map<std::string, std::string> QueryArgs(const std::string &path)
{
    std::map<std::string, std::string> out;
    auto at = path.find('?');
    if (at == std::string::npos)
        return out;
    std::istringstream in(path.substr(at + 1));
    std::string pair;
    while (std::getline(in, pair, '&'))
    {
        auto eq = pair.find('=');
        if (eq == std::string::npos || !out.emplace(pair.substr(0, eq), pair.substr(eq + 1)).second)
            throw std::invalid_argument("INVALID_QUERY");
    }
    return out;
}
long long Number(const std::map<std::string, std::string> &args, const std::string &key, long long d)
{
    auto it = args.find(key);
    if (it == args.end())
        return d;
    if (it->second.empty() || it->second.find_first_not_of("0123456789") != std::string::npos)
        throw std::invalid_argument("INVALID_QUERY");
    return std::stoll(it->second);
}
} // namespace
ModelGateService::ModelGateService(ModelGateConfig c)
    : initial_(c), traffic_(c), persistence_(c), stream_pool_(c.stream_threads, c.stream_queue, "stream")
{
    if (c.auth_enabled && Env(c.admin_key_env).size() < 24)
        throw std::runtime_error("ADMIN_KEY_ENV_REQUIRES_AT_LEAST_24_CHARACTERS");
    for (const auto &u : c.upstreams)
        if (!u.api_key_env.empty() && Env(u.api_key_env).empty())
            throw std::runtime_error("MISSING_UPSTREAM_CREDENTIAL");
    if (c.batch_admission_limit)
        batch_pool_ = std::make_unique<WorkThreadPool>(c.batch_threads, c.batch_admission_limit, "batch");
    auto stored = persistence_.Load();
    long long version = 1;
    if (stored.is_object())
    {
        c = Merge(c, stored.at("configuration"));
        version = stored.at("version");
    }
    else if (c.mysql.enabled)
    {
        version = 0;
        if (!persistence_.Save(Dynamic(c), 0, version))
        {
            stored = persistence_.Load();
            c = Merge(c, stored.at("configuration"));
            version = stored.at("version");
        }
    }
    Publish(c, version);
    if (initial_.stream_async)
        async_streams_ = std::make_unique<AsyncUpstreamStreams>();
}
ModelGateService::~ModelGateService()
{
    Stop();
}
std::shared_ptr<ModelGateService::Snapshot> ModelGateService::SnapshotNow() const
{
    return std::atomic_load(&snapshot_);
}
void ModelGateService::Publish(const ModelGateConfig &c, long long v)
{
    auto s = std::make_shared<Snapshot>();
    s->config = c;
    s->version = v;
    auto previous = SnapshotNow();
    if (previous && ConfigJson(previous->config)["upstreams"] == ConfigJson(c)["upstreams"])
        s->router = previous->router;
    else
        s->router = std::make_shared<UpstreamRegistry>(c.upstreams, c.circuit_failures, c.circuit_open_ms,
                                                       c.half_open_probes);
    for (std::size_t a = 0; a < c.agents.size(); ++a)
        for (std::size_t k = 0; k < c.agents[a]["keys"].size(); ++k)
            s->key_index.emplace(c.agents[a]["keys"][k].at("digest").get<std::string>(),
                                 std::make_pair(a, k));
    std::atomic_store(&snapshot_, s);
    history_[v] = Dynamic(c);
    while (history_.size() > 64)
        history_.erase(history_.begin());
}
void ModelGateService::StartHealthChecks()
{
    if (health_thread_.joinable())
        return;
    health_thread_ = std::thread([this] { HealthLoop(); });
    lease_thread_ = std::thread([this] { LeaseLoop(); });
    config_thread_ = std::thread([this] { ConfigLoop(); });
}
void ModelGateService::Stop()
{
    if (stopped_.exchange(true))
        return;
    BeginStop();
    if (health_thread_.joinable())
        health_thread_.join();
    if (config_thread_.joinable())
        config_thread_.join();
    if (lease_thread_.joinable())
        lease_thread_.join();
    stream_pool_.stop();
    if (batch_pool_)
        batch_pool_->stop();
    if (async_streams_)
        async_streams_->Stop();
    persistence_.Stop();
}
void ModelGateService::HealthLoop()
{
    while (!stopping_)
    {
        auto s = SnapshotNow();
        for (const auto &u : s->config.upstreams)
        {
            if (stopping_)
                break;
            if (u.enabled)
                s->router->MarkHealthy(u.name, UpstreamClient::Probe(u, 500));
        }
        std::unique_lock<std::mutex> g(wait_mutex_);
        wake_.wait_for(g, std::chrono::milliseconds(s->config.health_interval_ms),
                       [this] { return stopping_.load(); });
    }
}
void ModelGateService::ConfigLoop()
{
    while (!stopping_)
    {
        if (initial_.mysql.enabled)
        {
            config_sync_last_attempt_ms_ = UnixMillis();
            try
            {
                auto stored = persistence_.Poll();
                if (stored.is_object())
                {
                    auto authoritative = stored.at("version").get<long long>();
                    config_authoritative_version_ = authoritative;
                    if (authoritative > SnapshotNow()->version)
                    {
                        std::lock_guard<std::mutex> g(admin_mutex_);
                        if (authoritative > SnapshotNow()->version)
                        {
                            auto next = Merge(initial_, stored.at("configuration"));
                            Publish(next, authoritative);
                            auto propagation =
                                std::max<long long>(0, stored.at("database_time_ms").get<long long>() -
                                                           stored.at("updated_at_ms").get<long long>());
                            config_propagation_ms_ = propagation;
                            std::lock_guard<std::mutex> samples(config_samples_mutex_);
                            config_propagation_samples_.push_back(propagation);
                            if (config_propagation_samples_.size() > 1024)
                                config_propagation_samples_.pop_front();
                        }
                    }
                    config_sync_last_success_ms_ = UnixMillis();
                }
            }
            catch (...)
            {
                ++config_sync_errors_;
            }
        }
        std::unique_lock<std::mutex> g(wait_mutex_);
        wake_.wait_for(g, std::chrono::milliseconds(initial_.config_poll_ms),
                       [this] { return stopping_.load(); });
    }
}
json ModelGateService::SyncStats()
{
    auto last = config_sync_last_success_ms_.load(), now = UnixMillis();
    auto version = SnapshotNow()->version;
    json j = {
        {"config_version", version},
        {"config_authoritative_version", config_authoritative_version_.load()},
        {"config_sync_last_success_ms", last},
        {"config_sync_last_attempt_ms", config_sync_last_attempt_ms_.load()},
        {"config_sync_errors_total", config_sync_errors_.load()},
        {"config_propagation_delay_ms", config_propagation_ms_.load()},
        {"config_sync_stale", initial_.mysql.enabled && (!last || now - last > initial_.config_stale_ms)},
        {"config_versions_behind", std::max<long long>(0, config_authoritative_version_.load() - version)}};
    std::lock_guard<std::mutex> g(config_samples_mutex_);
    std::vector<long long> v(config_propagation_samples_.begin(), config_propagation_samples_.end());
    std::sort(v.begin(), v.end());
    for (int p : {50, 95, 99})
        j["config_propagation_p" + std::to_string(p) + "_ms"] = v.empty() ? 0 : v[(v.size() - 1) * p / 100];
    return j;
}
void ModelGateService::LeaseLoop()
{
    while (!stopping_)
    {
        std::unique_lock<std::mutex> g(wait_mutex_);
        if (wake_.wait_for(g, std::chrono::milliseconds(initial_.redis.lease_ms / 3),
                           [this] { return stopping_.load(); }))
            break;
        g.unlock();
        traffic_.Renew();
    }
}
HttpResponse ModelGateService::Error(int status, const std::string &code,
                                     const std::string &retry_after) const
{
    HttpResponse r;
    r.status = status;
    r.body = json{{"error", {{"message", code}, {"type", "modelgate_error"}, {"code", code}}}}.dump();
    if (!retry_after.empty())
        r.headers.emplace_back("Retry-After", retry_after);
    else if (status == 429 || status == 503)
        r.headers.emplace_back("Retry-After", status == 429 ? "60" : "1");
    return r;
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
bool ModelGateService::StartAttempt(RequestContext &ctx, const UpstreamConfig &upstream, const Lease &lease)
{
    const int next = ctx.upstream_attempts + 1;
    if (initial_.usage_ledger && !persistence_.BeginUsageAttempt(ctx, upstream.name, next, lease.budget))
        return false;
    ctx.upstream_attempts = next;
    ctx.upstream_id = upstream.name;
    ctx.usage = nullptr;
    if (!ctx.LeaseAlive() || !ctx.client_alive() || std::chrono::steady_clock::now() >= ctx.deadline)
    {
        FinishAttempt(ctx, 0, true, false);
        return false;
    }
    ++upstream_requests_;
    return true;
}
void ModelGateService::FinishAttempt(RequestContext &ctx, int status, bool not_sent, bool usage_final)
{
    if (!initial_.usage_ledger)
        return;
    if (!usage_final)
        ctx.usage = nullptr; // In particular, SSE closed without DONE cannot prove final usage.
    const auto *state = ctx.usage.is_object() ? "confirmed" : not_sent ? "not_sent" : "unknown";
    ctx.metered_attempts.push_back({{"number", ctx.upstream_attempts}, {"status", status},
                                    {"state", state}, {"usage", ctx.usage}});
}
void ModelGateService::ObserveUpstream(const UpstreamTimings &t, std::chrono::steady_clock::time_point start)
{
    if (t.connect > 0)
        upstream_connect_.Observe(t.connect);
    if (t.first_byte > 0)
        upstream_first_byte_.Observe(t.first_byte);
    if (t.first_body > 0)
        upstream_first_body_.Observe(t.first_body);
    upstream_total_.Observe(t.total);
    upstream_latency_us_ +=
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
    ++upstream_completed_;
}
// Admission owns its permits across every attempt and through terminal bookkeeping. Only one
// attempt is live at a time: Process starts it; curl hands ownership to the completion worker.
struct ModelGateService::AsyncStream : std::enable_shared_from_this<AsyncStream>
{
    ModelGateService &service;
    std::shared_ptr<RequestContext> ctx;
    std::shared_ptr<Snapshot> snapshot;
    std::shared_ptr<Lease> lease;
    std::shared_ptr<AdmissionPermit> permit, batch_permit;
    std::string body;
    Sink sink, try_sink;
    std::function<void()> done, abort_output;
    std::vector<std::string> tried;

    AsyncStream(ModelGateService &service, std::shared_ptr<RequestContext> ctx,
                std::shared_ptr<Snapshot> snapshot, std::shared_ptr<Lease> lease,
                std::shared_ptr<AdmissionPermit> permit, std::shared_ptr<AdmissionPermit> batch_permit,
                std::string body, Sink sink, Sink try_sink,
                std::function<void()> done, std::function<void()> abort_output)
        : service(service), ctx(std::move(ctx)), snapshot(std::move(snapshot)), lease(std::move(lease)),
          permit(std::move(permit)), batch_permit(std::move(batch_permit)), body(std::move(body)),
          sink(std::move(sink)), try_sink(std::move(try_sink)), done(std::move(done)),
          abort_output(std::move(abort_output)) {}

    bool Dead() const
    {
        return service.stopping_ || ctx->cancelled || !ctx->LeaseAlive() || !ctx->client_alive();
    }
    void Finish(int status, const std::string &error) noexcept
    {
        try { service.Finalize(ctx, lease, status, error); } catch (...) {}
        permit.reset();
        batch_permit.reset();
        try { done(); } catch (...) {}
    }
    void Cancel(const char *code = "REQUEST_CANCELLED") noexcept
    {
        ctx->cancelled = true;
        try { abort_output(); } catch (...) {}
        Finish(499, code);
    }
    void Fail(int status, const std::string &error, const std::string &retry_after = {}) noexcept
    {
        try
        {
            bool accepted = false;
            if (ctx->response_committed)
            {
                // No change to HTTP status or upstream after SSE headers have been accepted.
                auto bytes = Chunk("event: error\ndata: " +
                    json{{"error", {{"code", error}}}, {"request_id", ctx->request_id}}.dump() + "\n\n");
                bytes += "0\r\n\r\n";
                accepted = sink(bytes);
            }
            else
            {
                auto response = service.Error(status, error, retry_after);
                response.headers.emplace_back("X-Request-Id", ctx->request_id);
                accepted = sink(response.serialize());
            }
            if (!accepted && status != 504)
            {
                Cancel();
                return;
            }
        }
        catch (...) { try { abort_output(); } catch (...) {} }
        Finish(status, error);
    }
    void Start() noexcept
    {
        try
        {
            if (Dead())
                return Cancel();
            const auto now = std::chrono::steady_clock::now();
            if (now >= ctx->deadline)
                return Fail(504, "UPSTREAM_TIMEOUT");
            if (tried.empty() && now - ctx->start > std::chrono::milliseconds(snapshot->config.queue_timeout_ms))
                return Fail(503, "QUEUE_TIMEOUT");
            auto upstream = snapshot->router->Pick(ctx->model, tried);
            if (!upstream)
                return Fail(503, "NO_HEALTHY_UPSTREAM");
            tried.push_back(upstream->name);
            if (!service.StartAttempt(*ctx, *upstream, *lease))
            {
                snapshot->router->Report(upstream->name, false, upstream->circuit_epoch, true);
                if (Dead())
                    return Cancel();
                if (std::chrono::steady_clock::now() >= ctx->deadline)
                    return Fail(504, "UPSTREAM_TIMEOUT");
                return Fail(503, "USAGE_INTENT_UNAVAILABLE");
            }
            auto self = shared_from_this();
            const bool accepted = service.async_streams_->Submit(*upstream,
                upstream->served_model.empty() ? body : UpstreamBody(*upstream, body),
                [self](int, const std::string &)
                {
                    if (self->Dead() || std::chrono::steady_clock::now() >= self->ctx->deadline)
                        return false;
                    return self->try_sink(CommitStream(*self->ctx));
                },
                [self](const char *bytes, std::size_t n)
                {
                    using Write = AsyncUpstreamStreams::Write;
                    if (self->Dead() || std::chrono::steady_clock::now() >= self->ctx->deadline)
                        return Write::Abort;
                    const auto begin = std::chrono::steady_clock::now();
                    const auto accepted = self->try_sink(Chunk(std::string(bytes, n)));
                    self->service.response_enqueue_.Observe(
                        std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count());
                    return accepted ? Write::Accepted : Write::Pause;
                },
                [self, name = upstream->name, epoch = upstream->circuit_epoch, now](StreamResult result)
                { self->Complete(name, epoch, now, std::move(result)); }, ctx,
                snapshot->config.response_max_bytes, snapshot->config.slow_client_timeout_ms);
            if (!accepted)
            {
                service.FinishAttempt(*ctx, 0, true, false);
                snapshot->router->Report(upstream->name, false, upstream->circuit_epoch, true);
                Cancel();
            }
        }
        catch (...) { Fail(500, "INTERNAL_ERROR"); }
    }
    void Complete(const std::string &upstream, long long epoch, std::chrono::steady_clock::time_point start,
                  StreamResult result) noexcept
    {
        try
        {
            service.FinishAttempt(*ctx, result.status, result.safe_retry, result.ok);
            service.ObserveUpstream(result.timings, start);
            const bool slow = result.error == "SLOW_CLIENT_TIMEOUT";
            const bool dead = Dead();
            const bool late = std::chrono::steady_clock::now() >= ctx->deadline;
            const bool failure = (!result.ok || result.status >= 500 || result.status == 429) && !dead && !slow;
            snapshot->router->Report(upstream, failure, epoch, dead || slow || late);
            if (failure) ++service.upstream_errors_;
            if (dead || slow)
                return Cancel(slow ? "SLOW_CLIENT_TIMEOUT" : "REQUEST_CANCELLED");
            if (late)
                return Fail(504, "UPSTREAM_TIMEOUT");
            if (RetryAttempt(*ctx, snapshot->config, tried.size(), result.safe_retry, result.status,
                             result.retry_after))
                return Start();
            if (result.ok)
            {
                if (!sink("0\r\n\r\n"))
                    return Cancel();
                return Finish(200, "");
            }
            if (ctx->response_committed || result.status < 400)
                return Fail(result.error == "UPSTREAM_TIMEOUT" ? 504 : 502,
                            result.error.empty() ? "UPSTREAM_FAILED" : result.error);
            Fail(result.status, "UPSTREAM_HTTP_" + std::to_string(result.status), result.retry_after);
        }
        catch (...) { Fail(500, "INTERNAL_ERROR"); }
    }
};
void ModelGateService::Process(const HttpRequest &r, Sink sink, std::function<void()> done,
                               std::function<bool()> alive, Sink try_sink, std::function<void()> abort_output)
{
    const auto s = SnapshotNow();
    const auto path = r.path.substr(0, r.path.find('?'));
    auto send = [&](HttpResponse out)
    {
        sink(out.serialize());
        done();
    };
    if (path.rfind("/admin/", 0) == 0)
    {
        send(Admin(r, s));
        return;
    }
    if (r.method == "GET" && (path == "/console" || path == "/console/style.css" || path == "/console/app.js"))
    {
        HttpResponse out;
        if (path == "/console")
        {
            out.content_type = "text/html; charset=utf-8";
            out.body = console::Index;
        }
        else if (path == "/console/style.css")
        {
            out.content_type = "text/css; charset=utf-8";
            out.body = console::Style;
        }
        else
        {
            out.content_type = "text/javascript; charset=utf-8";
            out.body = console::Script;
        }
        out.headers = {{"Cache-Control", "no-store"}, {"X-Content-Type-Options", "nosniff"},
                       {"Content-Security-Policy", "default-src 'self'; object-src 'none'; base-uri 'none'; "
                                                   "frame-ancestors 'none'; form-action 'none'"}};
        send(std::move(out));
        return;
    }
    if (path == "/healthz" && r.method == "GET")
    {
        HttpResponse out;
        out.body = json{{"service", "ModelGate"},
                        {"healthy", s->router->HealthyCount()},
                        {"active", active_.load()},
                        {"config_version", s->version}}
                       .dump();
        send(out);
        return;
    }
    if (path == "/metrics")
    {
        if (r.method != "GET")
        {
            send(Error(405, "METHOD_NOT_ALLOWED"));
            return;
        }
        if (s->config.auth_enabled && !SecureEqual(Bearer(r), Env(s->config.admin_key_env)))
        {
            send(Error(401, "ADMIN_AUTH_REQUIRED"));
            return;
        }
        HttpResponse out;
        out.content_type = "text/plain; version=0.0.4";
        out.body = MetricsText();
        send(out);
        return;
    }
    if (path == "/v1/models")
    {
        if (r.method != "GET")
        {
            send(Error(405, "METHOD_NOT_ALLOWED"));
            return;
        }
        json agent;
        bool source_limited = false;
        if (!Authenticate(r, s, agent, &source_limited))
        {
            send(Error(source_limited ? 429 : 401, source_limited ? "AUTH_SOURCE_LIMIT" : "INVALID_API_KEY"));
            return;
        }
        auto data = json::array();
        for (const auto &m : s->router->Models())
            if (ModelEnabled(s->config, m) &&
                (!s->config.auth_enabled ||
                 std::find(agent["models"].begin(), agent["models"].end(), json(m)) != agent["models"].end()))
                data.push_back({{"id", m}, {"object", "model"}, {"owned_by", "ModelGate"}});
        HttpResponse out;
        out.body = json{{"object", "list"}, {"data", data}}.dump();
        send(out);
        return;
    }
    if (path != "/v1/chat/completions")
    {
        send(Error(404, "NOT_FOUND"));
        return;
    }
    if (r.method != "POST")
    {
        send(Error(405, "METHOD_NOT_ALLOWED"));
        return;
    }
    auto ctx = std::make_shared<RequestContext>();
    ctx->start = r.received_at;
    ctx->deadline = ctx->start + std::chrono::milliseconds(s->config.request_timeout_ms);
    ctx->client_alive = [this, alive] { return !stopping_ && alive(); };
    ++requests_;
    queue_wait_.Observe(std::chrono::duration<double>(std::chrono::steady_clock::now() - ctx->start).count());
    auto reject = [&](int status, const std::string &code)
    {
        Finalize(ctx, nullptr, status, code);
        auto out = Error(status, code);
        out.headers.emplace_back("X-Request-Id", ctx->request_id);
        send(out);
    };
    if (stopping_)
    {
        reject(503, "SERVICE_SHUTTING_DOWN");
        return;
    }
    if (std::chrono::steady_clock::now() - ctx->start > std::chrono::milliseconds(s->config.queue_timeout_ms))
    {
        reject(503, "QUEUE_TIMEOUT");
        return;
    }
    if (r.body.size() > s->config.request_max_bytes)
    {
        reject(413, "REQUEST_TOO_LARGE");
        return;
    }
    json body;
    try
    {
        body = json::parse(r.body);
    }
    catch (...)
    {
        reject(400, "BAD_JSON");
        return;
    }
    if (!body.is_object() || !body.contains("model") || !body["model"].is_string() ||
        body["model"].get<std::string>().empty())
    {
        reject(400, "MISSING_MODEL");
        return;
    }
    if (body["model"].get<std::string>().size() > 128)
    {
        reject(400, "INVALID_MODEL");
        return;
    }
    ctx->model = body["model"];
    if (!body.contains("messages") || !body["messages"].is_array())
    {
        reject(400, "INVALID_MESSAGES");
        return;
    }
    for (const auto &m : body["messages"])
    {
        if (!m.is_object() || !m.contains("role") || !m["role"].is_string() ||
            (!m.contains("content") && !m.contains("tool_calls")))
        {
            reject(400, "INVALID_MESSAGES");
            return;
        }
        if (m.contains("content") && !m["content"].is_string() && !m["content"].is_array() &&
            !m["content"].is_null())
        {
            reject(400, "INVALID_MESSAGES");
            return;
        }
    }
    if (body.contains("stream") && !body["stream"].is_boolean())
    {
        reject(400, "INVALID_STREAM");
        return;
    }
    ctx->stream = body.value("stream", false);
    for (auto k : {"max_tokens", "max_completion_tokens"})
        if (body.contains(k) && (!body[k].is_number_integer() || body[k].get<long long>() < 1 ||
                                 body[k].get<long long>() > 1000000000))
        {
            reject(400, "INVALID_TOKEN_LIMIT");
            return;
        }
    for (auto field : {"temperature", "top_p"})
        if (body.contains(field) &&
            (!body[field].is_number() || body[field].get<double>() < 0 ||
             body[field].get<double>() > (std::string(field) == "temperature" ? 2 : 1)))
        {
            reject(400, "INVALID_SAMPLING_PARAMETER");
            return;
        }
    if (body.contains("n") &&
        (!body["n"].is_number_integer() || body["n"].get<long long>() < 1 || body["n"].get<long long>() > 16))
    {
        reject(400, "INVALID_N");
        return;
    }
    if (body.contains("tools") && !body["tools"].is_array())
    {
        reject(400, "INVALID_TOOLS");
        return;
    }
    json agent;
    bool source_limited = false;
    if (!Authenticate(r, s, agent, &source_limited))
    {
        reject(source_limited ? 429 : 401, source_limited ? "AUTH_SOURCE_LIMIT" : "INVALID_API_KEY");
        return;
    }
    ctx->agent_id = agent.at("agent_id");
    ctx->batch = agent.value("traffic_class", std::string("online")) == "batch";
    if (s->config.auth_enabled &&
        std::find(agent["models"].begin(), agent["models"].end(), json(ctx->model)) == agent["models"].end())
    {
        reject(403, "MODEL_FORBIDDEN");
        return;
    }
    if (!ModelEnabled(s->config, ctx->model) || !s->router->HasModel(ctx->model))
    {
        reject(404, "MODEL_NOT_FOUND");
        return;
    }
    Limits al = ReadLimits(agent.value("limits", json::object()), s->config.agent_defaults), ml;
    if (agent.contains("model_limits") && agent["model_limits"].contains(ctx->model))
        ml = ReadLimits(agent["model_limits"][ctx->model]);
    long long budget = 0;
    if (body.contains("modelgate_token_budget"))
    {
        if (!body["modelgate_token_budget"].is_number_integer() ||
            body["modelgate_token_budget"].get<long long>() < 1 ||
            body["modelgate_token_budget"].get<long long>() > 1000000000)
        {
            reject(400, "INVALID_TOKEN_BUDGET");
            return;
        }
        budget = body["modelgate_token_budget"].get<long long>();
        body.erase("modelgate_token_budget");
    }
    if ((s->config.tpm_limit > 0 || al.tpm > 0 || ml.tpm > 0) && budget == 0)
    {
        reject(400, "TOKEN_BUDGET_REQUIRED");
        return;
    }
    if (budget > 0 &&
        ((body.contains("max_tokens") && body["max_tokens"].get<long long>() > budget) ||
         (body.contains("max_completion_tokens") && body["max_completion_tokens"].get<long long>() > budget)))
    {
        reject(400, "INVALID_TOKEN_BUDGET");
        return;
    }
    if (ctx->stream && body.contains("stream_options") && !body["stream_options"].is_object())
    {
        reject(400, "INVALID_STREAM_OPTIONS");
        return;
    }
    for (const auto &policy : s->config.models)
        if (policy.at("name") == ctx->model)
        {
            if (policy.contains("max_completion_tokens"))
            {
                auto cap = policy.at("max_completion_tokens").get<long long>();
                if ((body.contains("max_tokens") && body["max_tokens"].get<long long>() > cap) ||
                    (body.contains("max_completion_tokens") &&
                     body["max_completion_tokens"].get<long long>() > cap))
                {
                    reject(400, "MODEL_OUTPUT_LIMIT");
                    return;
                }
                if (!body.contains("max_tokens") && !body.contains("max_completion_tokens"))
                    body["max_completion_tokens"] = budget > 0 ? std::min(cap, budget) : cap;
            }
            if (policy.contains("context_tokens"))
            {
                auto context = policy.at("context_tokens").get<long long>();
                if ((budget > 0 && budget > context) ||
                    (body.contains("max_tokens") && body["max_tokens"].get<long long>() > context) ||
                    (body.contains("max_completion_tokens") &&
                     body["max_completion_tokens"].get<long long>() > context))
                {
                    reject(400, "MODEL_CONTEXT_BUDGET_LIMIT");
                    return;
                }
            }
        }
    if (budget > 0)
    {
        auto output = body.contains("max_completion_tokens") ? body["max_completion_tokens"].get<long long>()
                                                             : body.value("max_tokens", 0LL);
        if (output * body.value("n", 1LL) > budget)
        {
            reject(400, "INVALID_TOKEN_BUDGET");
            return;
        }
    }
    std::shared_ptr<AdmissionPermit> stream_permit, batch_permit;
    if (ctx->batch)
    {
        batch_permit = std::make_shared<AdmissionPermit>(batch_admission_inflight_,
                                                         s->config.batch_admission_limit);
        if (!batch_permit->Held())
        {
            ++batch_admission_rejected_;
            reject(503, "BATCH_ADMISSION_LIMIT");
            return;
        }
    }
    if (ctx->stream && s->config.stream_admission_limit != 0)
    {
        // Bound waiting plus executing streams before any shared lease is acquired.
        stream_permit = std::make_shared<AdmissionPermit>(stream_admission_inflight_,
                                                       s->config.stream_admission_limit);
        if (!stream_permit->Held())
        {
            ++stream_admission_rejected_;
            reject(503, "STREAM_ADMISSION_LIMIT");
            return;
        }
    }
    std::shared_ptr<Lease> lease;
    std::string error;
    const auto acquire_start = std::chrono::steady_clock::now();
    const bool acquired =
        traffic_.Acquire(ctx, al, ml, budget, lease, error,
                         Limits{s->config.rpm_limit, s->config.tpm_limit, s->config.max_concurrency});
    quota_acquire_.Observe(
        std::chrono::duration<double>(std::chrono::steady_clock::now() - acquire_start).count());
    if (!acquired)
    {
        stream_permit.reset();
        batch_permit.reset();
        if (error == "BATCH_SHARED_LIMIT" || error == "BATCH_TPM_LIMIT")
            ++batch_shared_rejected_;
        reject(error == "REDIS_DEADLINE"                                         ? 504
               : (error.rfind("REDIS_", 0) == 0 || error == "QUOTA_STATE_ERROR") ? 503
                                                                                 : 429,
               error);
        return;
    }
    ++active_;
    if (ctx->stream)
    {
        ++streams_;
        ++stream_active_;
        body["stream_options"]["include_usage"] = true;
    }
    if (ctx->stream || ctx->batch)
    {
        if (ctx->stream && async_streams_ && try_sink && abort_output)
        {
            auto job = std::make_shared<AsyncStream>(*this, ctx, s, lease, std::move(stream_permit),
                                                     std::move(batch_permit), body.dump(), sink,
                                                     std::move(try_sink), done,
                                                     std::move(abort_output));
            job->Start();
            return;
        }
        Task task;
        task.enqueued = ctx->start;
        task.deadline =
            std::min(ctx->deadline, ctx->start + std::chrono::milliseconds(s->config.queue_timeout_ms));
        task.onExpire_ = [this, ctx, lease, sink, done]
        {
            try
            {
                auto out = Error(503, "QUEUE_TIMEOUT");
                out.headers.emplace_back("X-Request-Id", ctx->request_id);
                sink(out.serialize());
                done();
            }
            catch (...)
            {
            }
            Finalize(ctx, lease, 503, "QUEUE_TIMEOUT");
        };
        task.run_ = [this, ctx, s, lease, body = body.dump(), sink, done]
        { Execute(ctx, s, lease, body, sink, done); };
        auto &pool = ctx->stream ? stream_pool_ : *batch_pool_;
        // Keep local permits alive even if submission rejects and destroys its copy of Task.
        if (stream_permit || batch_permit)
            task.onComplete_ = [stream_permit, batch_permit] {};
        if (pool.submit(std::move(task)) != TaskQueue::PushResult::Success)
        {
            const auto *code = ctx->stream ? "STREAM_QUEUE_FULL" : "BATCH_QUEUE_FULL";
            Finalize(ctx, lease, 503, code);
            auto out = Error(503, code);
            out.headers.emplace_back("X-Request-Id", ctx->request_id);
            send(out);
        }
    }
    else
        Execute(ctx, s, lease, body.dump(), std::move(sink), std::move(done));
}
void ModelGateService::Execute(const std::shared_ptr<RequestContext> &ctx, const std::shared_ptr<Snapshot> &s,
                               const std::shared_ptr<Lease> &lease, std::string body, Sink sink,
                               std::function<void()> done)
{
    struct Done
    {
        std::function<void()> f;
        ~Done()
        {
            try
            {
                f();
            }
            catch (...)
            {
            }
        }
    } completion{done};
    const auto original_sink = std::move(sink);
    sink = [this, original_sink](const std::string &bytes)
    {
        const auto begin = std::chrono::steady_clock::now();
        const bool accepted = original_sink(bytes);
        response_enqueue_.Observe(
            std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count());
        return accepted;
    };
    auto fail = [&](int status, const std::string &error)
    {
        if (ctx->response_committed && ctx->stream)
        {
            sink(Chunk("event: error\ndata: " +
                       json{{"error", {{"code", error}}}, {"request_id", ctx->request_id}}.dump() + "\n\n"));
            sink("0\r\n\r\n");
        }
        else if (!ctx->response_committed)
        {
            auto out = Error(status, error);
            out.headers.emplace_back("X-Request-Id", ctx->request_id);
            sink(out.serialize());
        }
        Finalize(ctx, lease, status, error);
    };
    try
    {
        if (std::chrono::steady_clock::now() - ctx->start >
            std::chrono::milliseconds(s->config.queue_timeout_ms))
        {
            fail(503, "QUEUE_TIMEOUT");
            return;
        }
        std::vector<std::string> tried;
        for (int attempt = 0; attempt < s->config.retry_attempts; ++attempt)
        {
            if (stopping_ || ctx->cancelled || !ctx->LeaseAlive() || !ctx->client_alive())
            {
                ctx->cancelled = true;
                fail(499, "REQUEST_CANCELLED");
                return;
            }
            if (std::chrono::steady_clock::now() >= ctx->deadline)
            {
                fail(504, "UPSTREAM_TIMEOUT");
                return;
            }
            auto u = s->router->Pick(ctx->model, tried);
            if (!u)
            {
                fail(503, "NO_HEALTHY_UPSTREAM");
                return;
            }
            tried.push_back(u->name);
            if (!StartAttempt(*ctx, *u, *lease))
            {
                s->router->Report(u->name, false, u->circuit_epoch, true);
                if (ctx->cancelled || !ctx->LeaseAlive() || !ctx->client_alive())
                {
                    ctx->cancelled = true;
                    Finalize(ctx, lease, 499, "REQUEST_CANCELLED");
                }
                else if (std::chrono::steady_clock::now() >= ctx->deadline)
                    fail(504, "UPSTREAM_TIMEOUT");
                else
                    fail(503, "USAGE_INTENT_UNAVAILABLE");
                return;
            }
            const auto start = std::chrono::steady_clock::now();
            UpstreamTimings timing;
            int status = 0;
            bool ok = false, safe = false;
            std::string response, error, retry_after;
            const auto mapped_body = u->served_model.empty() ? std::string{} : UpstreamBody(*u, body);
            const auto &outbound_body = u->served_model.empty() ? body : mapped_body;
            if (ctx->stream)
            {
                auto result = UpstreamClient::Stream(
                    *u, outbound_body,
                    [&](int, const std::string &)
                    {
                        if (!ctx->LeaseAlive() || ctx->cancelled ||
                            std::chrono::steady_clock::now() >= ctx->deadline)
                            return false;
                        return sink(CommitStream(*ctx));
                    },
                    [&](const char *p, size_t n)
                    {
                        if (stopping_)
                            ctx->cancelled = true;
                        return !ctx->cancelled && ctx->LeaseAlive() &&
                               std::chrono::steady_clock::now() < ctx->deadline &&
                               sink(Chunk(std::string(p, n)));
                    },
                    ctx, s->config.response_max_bytes);
                timing = result.timings;
                status = result.status;
                ok = result.ok;
                safe = result.safe_retry;
                response = std::move(result.body);
                error = result.error;
                retry_after = result.retry_after;
            }
            else
            {
                auto result = UpstreamClient::Complete(*u, outbound_body, ctx, s->config.response_max_bytes);
                timing = result.timings;
                status = result.status;
                ok = result.transport_ok;
                safe = result.safe_retry;
                response = std::move(result.body);
                error = result.error;
                retry_after = result.retry_after;
            }
            ObserveUpstream(timing, start);
            FinishAttempt(*ctx, status, safe, ok);
            const bool failure =
                (!ok || status >= 500 || status == 429) && !ctx->cancelled && ctx->client_alive();
            s->router->Report(u->name, failure, u->circuit_epoch,
                              ctx->cancelled || !ctx->LeaseAlive() || !ctx->client_alive() ||
                                  std::chrono::steady_clock::now() >= ctx->deadline);
            if (failure)
                ++upstream_errors_;
            if (ctx->cancelled || !ctx->LeaseAlive() || !ctx->client_alive())
            {
                ctx->cancelled = true;
                Finalize(ctx, lease, 499, "REQUEST_CANCELLED");
                return;
            }
            if (std::chrono::steady_clock::now() >= ctx->deadline)
            {
                fail(504, "UPSTREAM_TIMEOUT");
                return;
            }
            if (RetryAttempt(*ctx, s->config, tried.size(), safe, status, retry_after))
                continue;
            if (!ok && (ctx->response_committed || status < 300))
            {
                fail(error == "UPSTREAM_TIMEOUT" ? 504 : 502, error.empty() ? "UPSTREAM_FAILED" : error);
                return;
            }
            if (ctx->stream && ok)
            {
                if (!sink("0\r\n\r\n"))
                    ctx->cancelled = true;
                Finalize(ctx, lease, ctx->cancelled ? 499 : 200, ctx->cancelled ? "REQUEST_CANCELLED" : "");
                return;
            }
            HttpResponse out;
            const auto code = status >= 400 ? "UPSTREAM_HTTP_" + std::to_string(status) : "";
            // Upstream errors are normalized; never reflect provider credentials or debug details.
            if (!code.empty())
                out = Error(status, code, retry_after);
            else
            {
                out.status = status;
                out.body = std::move(response);
                out.headers.emplace_back("X-ModelGate-Upstream", u->name);
                out.headers.emplace_back("X-ModelGate-Tried", std::to_string(tried.size()));
                if (!retry_after.empty())
                    out.headers.emplace_back("Retry-After", retry_after);
            }
            out.headers.emplace_back("X-Request-Id", ctx->request_id);
            ctx->response_committed = true;
            if (!sink(out.serialize()))
                ctx->cancelled = true;
            Finalize(ctx, lease, ctx->cancelled ? 499 : status, ctx->cancelled ? "REQUEST_CANCELLED" : code);
            return;
        }
        fail(502, "UPSTREAM_FAILED");
    }
    catch (...)
    {
        fail(500, "INTERNAL_ERROR");
    }
}
void ModelGateService::Finalize(const std::shared_ptr<RequestContext> &c, const std::shared_ptr<Lease> &lease,
                                int status, const std::string &error)
{
    if (!c->Finish())
        return;
    const bool cancelled = c->cancelled.load();
    const bool success = status >= 200 && status < 300;
    const auto latency =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - c->start).count();
    latency_us_ += static_cast<long long>(latency * 1000);
    ++latency_count_;
    if (lease)
    {
        --active_;
        if (c->stream)
            --stream_active_;
    }
    if (cancelled)
        ++cancelled_;
    else if (success)
        ++success_;
    else
    {
        ++failed_;
        if (status == 429)
            ++limited_;
    }
    if (lease)
    {
        const auto start = std::chrono::steady_clock::now();
        long long actual = c->usage.is_object() ? c->usage.at("total_tokens").get<long long>() : -1;
        if (initial_.usage_ledger)
        {
            // One reservation belongs to the request. Safe pre-connect attempts cost zero;
            // an unobserved attempt retains the reservation instead of manufacturing a refund.
            actual = c->metered_attempts.size() == static_cast<std::size_t>(c->upstream_attempts) ? 0 : -1;
            for (const auto &attempt : c->metered_attempts)
            {
                if (actual < 0 || attempt.at("state") == "unknown")
                {
                    actual = -1;
                    break;
                }
                if (attempt.at("state") == "confirmed")
                    actual += attempt.at("usage").at("total_tokens").get<long long>();
            }
        }
        traffic_.Release(lease, actual);
        quota_release_.Observe(std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
    }
    if (c->usage.is_object())
    {
        ++usage_requests_;
        prompt_tokens_ += c->usage.at("prompt_tokens").get<long long>();
        completion_tokens_ += c->usage.at("completion_tokens").get<long long>();
        total_tokens_ += c->usage.at("total_tokens").get<long long>();
    }
    {
        std::lock_guard<std::mutex> g(metrics_mutex_);
        latencies_.push_back(latency);
        if (latencies_.size() > 8192)
            latencies_.pop_front();
    }
    const auto *name = cancelled ? "CANCELLED" : success ? "COMPLETED" : status == 504 ? "TIMEOUT" : "FAILED";
    json record = {{"request_id", c->request_id},
                          {"agent_id", c->agent_id},
                          {"model", c->model},
                          {"upstream_id", c->upstream_id},
                          {"request_time", c->request_time},
                          {"finish_time", UnixMillis()},
                          {"http_status", status},
                          {"state", name},
                          {"error", error},
                          {"stream", c->stream},
                          {"traffic_class", c->batch ? "batch" : "online"},
                          {"latency_ms", latency},
                          {"cancel_reason", cancelled ? error : ""},
                          {"usage", c->usage},
                          {"usage_source", c->usage.is_object() ? "upstream" : "unavailable"}};
    if (!c->metered_attempts.empty())
        record["metered_attempts"] = std::move(c->metered_attempts);
    persistence_.Enqueue(std::move(record));
    LOG_INFO((json{{"event", "request_finalized"},
                   {"request_id", c->request_id},
                   {"agent_id", c->agent_id},
                   {"model", c->model},
                   {"upstream", c->upstream_id},
                   {"upstream_attempts", c->upstream_attempts},
                   {"last_switch_reason", c->last_switch_reason},
                   {"response_committed", c->response_committed},
                   {"status", status},
                   {"state", name},
                   {"error", error},
                   {"latency_ms", latency}}
                  .dump()));
    ++audit_total_;
}
HttpResponse ModelGateService::Handle(const HttpRequest &r)
{
    std::string bytes;
    std::mutex mutex;
    std::condition_variable cv;
    bool done = false;
    Process(
        r,
        [&](const std::string &b)
        {
            bytes += b;
            return true;
        },
        [&]
        {
            std::lock_guard<std::mutex> g(mutex);
            done = true;
            cv.notify_one();
        });
    {
        std::unique_lock<std::mutex> g(mutex);
        cv.wait(g, [&] { return done; });
    }
    HttpResponse out;
    auto at = bytes.find(' ');
    if (at != std::string::npos)
        out.status = std::stoi(bytes.substr(at + 1));
    auto head = bytes.find("\r\n\r\n");
    out.body = head == std::string::npos ? bytes : bytes.substr(head + 4);
    return out;
}
std::string ModelGateService::MetricsText()
{
    std::ostringstream o;
    o << "# TYPE modelgate_pool_queued gauge\n# TYPE modelgate_pool_capacity gauge\n"
         "# TYPE modelgate_pool_queue_peak gauge\n# TYPE modelgate_pool_threads gauge\n"
         "# TYPE modelgate_pool_active gauge\n# TYPE modelgate_pool_rejected_total counter\n"
         "# TYPE modelgate_pool_expired_total counter\n# TYPE modelgate_pool_started_total counter\n"
         "# TYPE modelgate_pool_wait_seconds histogram\n# TYPE modelgate_pool_execution_seconds histogram\n";
    if (pool_metrics_)
        o << pool_metrics_();
    o << stream_pool_.metricsText();
    if (batch_pool_)
        o << batch_pool_->metricsText();
    o << "# TYPE modelgate_batch_admission_inflight gauge\nmodelgate_batch_admission_inflight "
      << batch_admission_inflight_ << '\n'
      << "# TYPE modelgate_batch_admission_rejected_total counter\nmodelgate_batch_admission_rejected_total "
      << batch_admission_rejected_ << '\n'
      << "# TYPE modelgate_batch_shared_rejected_total counter\nmodelgate_batch_shared_rejected_total "
      << batch_shared_rejected_ << '\n';
    o << "modelgate_stream_async_active " << (async_streams_ ? async_streams_->Active() : 0)
      << "\nmodelgate_stream_async_pauses_total " << (async_streams_ ? async_streams_->Pauses() : 0) << '\n'
      << "# TYPE modelgate_stream_async_completion_queue gauge\nmodelgate_stream_async_completion_queue "
      << (async_streams_ ? async_streams_->PendingCompletions() : 0) << '\n';
    o << "# TYPE modelgate_mysql_batch_seconds histogram\n"
      << "# TYPE modelgate_usage_intent_seconds histogram\n" << persistence_.MetricsText();
    for (const auto *name :
         {"requests_with_usage_total", "prompt_tokens_total", "completion_tokens_total", "usage_tokens_total",
          "requests_total", "requests_success_total", "requests_failed_total", "requests_limited_total",
          "requests_cancelled_total", "stream_total", "upstream_requests_total", "upstream_errors_total",
          "work_queue_rejected_total", "work_queue_expired_total", "audit_finalized_total",
          "auth_source_limited_total", "auth_source_overflow_total", "stream_admission_rejected_total"})
        o << "# TYPE modelgate_" << name << " counter\n";
    for (const auto *name : {"active_requests", "streaming_requests", "work_queue_size", "active_workers",
                             "send_pending_peak_bytes", "upstream_health", "circuit_breaker_state",
                             "stream_admission_inflight", "stream_admission_limit"})
        o << "# TYPE modelgate_" << name << " gauge\n";
    o << "# TYPE modelgate_upstream_latency_seconds summary\n"
         "# TYPE modelgate_task_wait_latency_seconds summary\n"
         "# TYPE modelgate_redis_pool_wait_seconds summary\n"
         "# TYPE modelgate_redis_operation_seconds summary\n";
    for (const auto &stage : {std::make_pair("receive_to_process", &queue_wait_),
                              {"quota_acquire", &quota_acquire_},
                              {"quota_release", &quota_release_},
                              {"upstream_connect", &upstream_connect_},
                              {"upstream_first_byte", &upstream_first_byte_},
                              {"upstream_total", &upstream_total_},
                              {"upstream_first_body", &upstream_first_body_},
                              {"response_enqueue", &response_enqueue_}})
    {
        const std::string name = std::string("modelgate_") + stage.first + "_seconds";
        o << "# TYPE " << name << " histogram\n" << stage.second->Text(name);
    }
    o << "# HELP modelgate_request_latency_seconds Quantiles over last 8192 finalized requests; lifetime "
         "sum/count.\n"
         "# TYPE modelgate_request_latency_seconds summary\n"
      << "modelgate_request_latency_seconds_sum " << latency_us_.load() / 1e6
      << "\nmodelgate_request_latency_seconds_count " << latency_count_ << "\n";
    o << "modelgate_requests_with_usage_total " << usage_requests_ << "\nmodelgate_prompt_tokens_total "
      << prompt_tokens_ << "\nmodelgate_completion_tokens_total " << completion_tokens_
      << "\nmodelgate_usage_tokens_total " << total_tokens_ << "\n";
    o << "modelgate_requests_total " << requests_ << "\nmodelgate_requests_success_total " << success_
      << "\nmodelgate_requests_failed_total " << failed_ << "\nmodelgate_requests_limited_total " << limited_
      << "\nmodelgate_requests_cancelled_total " << cancelled_ << "\nmodelgate_active_requests " << active_
      << "\nmodelgate_streaming_requests " << stream_active_ << "\nmodelgate_stream_total " << streams_
      << "\nmodelgate_upstream_requests_total " << upstream_requests_ << "\nmodelgate_upstream_errors_total "
      << upstream_errors_ << "\nmodelgate_upstream_latency_seconds_sum "
      << upstream_latency_us_.load() / 1000000.0 << "\nmodelgate_work_queue_size " << WorkThreadPool::queued
      << "\nmodelgate_work_queue_rejected_total " << WorkThreadPool::rejected << "\nmodelgate_active_workers "
      << WorkThreadPool::active << "\nmodelgate_task_wait_latency_seconds_sum "
      << WorkThreadPool::wait_us.load() / 1000000.0 << "\nmodelgate_task_wait_latency_seconds_count "
      << WorkThreadPool::started << "\nmodelgate_audit_finalized_total " << audit_total_ << "\n";
    o << "modelgate_upstream_latency_seconds_count " << upstream_completed_ << "\n";
    o << "modelgate_stream_admission_inflight " << stream_admission_inflight_.load() << "\n"
      << "modelgate_stream_admission_limit " << initial_.stream_admission_limit << "\n"
      << "modelgate_stream_admission_rejected_total " << stream_admission_rejected_.load() << "\n";
    o << "modelgate_send_pending_peak_bytes " << Metrics::conn_max_send_queue_bytes << "\n"
      << "# TYPE modelgate_send_budget_waits_total counter\nmodelgate_send_budget_waits_total "
      << Metrics::conn_send_budget_waits.load(std::memory_order_relaxed) << '\n';
    o << "modelgate_work_queue_expired_total " << WorkThreadPool::expired
      << "\nmodelgate_auth_source_limited_total " << auth_rejected_
      << "\nmodelgate_auth_source_overflow_total " << auth_source_overflow_ << "\n";
    for (const auto &j : {traffic_.Stats(), persistence_.Stats(), SyncStats()})
        for (auto it = j.begin(); it != j.end(); ++it)
        {
            if (!it.value().is_boolean() && !it.value().is_number())
                continue;
            const auto &key = it.key();
            const auto ends = [&](const std::string &suffix)
            {
                return key.size() >= suffix.size() &&
                       key.compare(key.size() - suffix.size(), suffix.size(), suffix) == 0;
            };
            if (key != "redis_pool_wait_seconds_sum" && key != "redis_pool_wait_seconds_count" &&
                key != "redis_operation_seconds_sum" && key != "redis_operation_seconds_count")
                o << "# TYPE modelgate_" << key << (ends("_total") ? " counter\n" : " gauge\n");
            if (it.value().is_boolean())
                o << "modelgate_" << it.key() << " " << (it.value().get<bool>() ? 1 : 0) << "\n";
            else if (it.value().is_number())
                o << "modelgate_" << it.key() << " " << it.value() << "\n";
        }
    std::vector<double> l;
    {
        std::lock_guard<std::mutex> g(metrics_mutex_);
        l.assign(latencies_.begin(), latencies_.end());
    }
    o << "# TYPE modelgate_request_latency_window_samples gauge\nmodelgate_request_latency_window_samples "
      << l.size() << "\n";
    std::sort(l.begin(), l.end());
    for (double p : {.50, .95, .99})
        o << "modelgate_request_latency_seconds{quantile=\"" << p << "\"} "
          << (l.empty() ? 0 : l[static_cast<size_t>((l.size() - 1) * p)] / 1000.0) << "\n";
    for (const auto &u : SnapshotNow()->router->Status())
        o << "modelgate_upstream_health{upstream=\"" << u["name"].get<std::string>() << "\"} "
          << (u["healthy"].get<bool>() ? 1 : 0) << "\nmodelgate_circuit_breaker_state{upstream=\""
          << u["name"].get<std::string>() << "\"} "
          << (u["circuit"] == "CLOSED" ? 0
              : u["circuit"] == "OPEN" ? 1
                                       : 2)
          << "\n";
    return o.str();
}
HttpResponse ModelGateService::Admin(const HttpRequest &r, const std::shared_ptr<Snapshot> &observed)
{
    const auto admin = Env(initial_.admin_key_env);
    if (admin.size() < 24 || !SecureEqual(Bearer(r), admin))
        return Error(401, "ADMIN_AUTH_REQUIRED");
    const auto path = r.path.substr(0, r.path.find('?'));
    auto ok = [](const json &data, int status = 200)
    {
        HttpResponse out;
        out.status = status;
        out.body = data.dump();
        return out;
    };
    try
    {
        if (r.method == "GET")
        {
            if (path == "/admin/status")
                return ok({{"version", observed->version},
                           {"active_requests", active_.load()},
                           {"streaming_requests", stream_active_.load()},
                           {"config_sync", SyncStats()},
                           {"traffic", traffic_.Stats()},
                           {"persistence", persistence_.Stats()},
                           {"upstreams", observed->router->Status()}});
            if (path == "/admin/metrics")
            {
                HttpResponse out;
                out.content_type = "text/plain";
                out.body = MetricsText();
                return out;
            }
            if (path == "/admin/config")
                return ok(
                    {{"version", observed->version}, {"configuration", Redact(Dynamic(observed->config))}});
            if (path == "/admin/usage/reconciliation")
            {
                if (!initial_.usage_ledger)
                    return Error(404, "USAGE_LEDGER_DISABLED");
                const auto args = QueryArgs(r.path);
                const auto upstream = args.find("upstream");
                const auto from = Number(args, "from", -1), to = Number(args, "to", -1);
                if (upstream == args.end() || upstream->second.empty() || upstream->second.size() > 128 ||
                    from < 0 || to <= from || to - from > 7 * 86400000LL)
                    return Error(400, "INVALID_QUERY_RANGE");
                return ok(persistence_.UsageSummary(upstream->second, from, to));
            }
            if (path == "/admin/audits" || path == "/admin/usage")
            {
                auto args = QueryArgs(r.path);
                auto to = Number(args, "to", UnixMillis()), from = Number(args, "from", to - 3600000),
                     limit = Number(args, "limit", 50), offset = Number(args, "offset", 0);
                if (to < from || to - from > 7 * 86400000LL || limit < 1 || limit > 200 || offset > 100000)
                    return Error(400, "INVALID_QUERY_RANGE");
                return ok({{"data", persistence_.Query(path == "/admin/usage", from, to, limit, offset)},
                           {"limit", limit},
                           {"offset", offset}});
            }
            std::string collection;
            if (path == "/admin/agents")
                collection = "agents";
            if (path == "/admin/models")
                collection = "models";
            if (path == "/admin/upstreams")
                collection = "upstreams";
            if (!collection.empty())
            {
                auto args = QueryArgs(r.path);
                auto limit = Number(args, "limit", 50), offset = Number(args, "offset", 0);
                if (limit < 1 || limit > 200 || offset > 100000)
                    return Error(400, "INVALID_PAGINATION");
                auto all = Dynamic(observed->config).at(collection);
                auto data = json::array();
                for (size_t i = static_cast<size_t>(offset);
                     i < all.size() && data.size() < static_cast<size_t>(limit); ++i)
                    data.push_back(Redact(all[i]));
                return ok({{"data", data},
                           {"version", observed->version},
                           {"limit", limit},
                           {"offset", offset},
                           {"total", all.size()}});
            }
            if (path == "/admin/upstreams/health")
                return ok({{"data", observed->router->Status()}});
            return Error(404, "NOT_FOUND");
        }
        if (r.method != "POST" && r.method != "PUT" && r.method != "PATCH" && r.method != "DELETE")
            return Error(405, "METHOD_NOT_ALLOWED");
        std::lock_guard<std::mutex> g(admin_mutex_);
        auto current = SnapshotNow();
        const auto match = r.header("if-match");
        if (match.empty())
            return Error(428, "CONFIG_VERSION_REQUIRED");
        if (match != std::to_string(current->version))
            return Error(409, "CONFIG_VERSION_CONFLICT");
        json input = json::object();
        if (!r.body.empty())
        {
            if (r.body.size() > initial_.request_max_bytes)
                return Error(413, "REQUEST_TOO_LARGE");
            input = json::parse(r.body);
            if (!input.is_object())
                return Error(400, "INVALID_PARAMETERS");
        }
        auto data = Dynamic(current->config);
        json result = json::object();
        int status = 200;
        if (path == "/admin/config" && r.method == "PUT")
        {
            for (auto it = input.begin(); it != input.end(); ++it)
            {
                if (!data.contains(it.key()))
                    return Error(400, "IMMUTABLE_OR_UNKNOWN_CONFIG_FIELD");
                data[it.key()] = it.value();
            }
        }
        else if (path == "/admin/config/rollback" && r.method == "POST")
        {
            auto v = input.at("version").get<long long>();
            auto it = history_.find(v);
            data = it != history_.end() ? it->second : persistence_.History(v);
            if (data.is_null())
                return Error(404, "CONFIG_VERSION_NOT_FOUND");
        }
        else
        {
            const std::string root = "/admin/";
            auto rest = path.substr(root.size());
            auto slash = rest.find('/');
            auto collection = rest.substr(0, slash);
            auto tail = slash == std::string::npos ? "" : rest.substr(slash + 1);
            if (collection != "agents" && collection != "models" && collection != "upstreams")
                return Error(404, "NOT_FOUND");
            auto &all = data[collection];
            const char *idfield = collection == "agents" ? "agent_id" : "name";
            auto keyat = tail.find("/keys");
            if (collection == "agents" && keyat != std::string::npos)
            {
                auto id = tail.substr(0, keyat);
                auto a = std::find_if(all.begin(), all.end(),
                                      [&](const json &x) { return x.at("agent_id") == id; });
                if (a == all.end())
                    return Error(404, "AGENT_NOT_FOUND");
                auto keytail = tail.substr(keyat + 5);
                auto &keys = (*a)["keys"];
                if (keytail.empty() && r.method == "POST")
                {
                    const std::string key = "mg_" + RandomId(), keyid = RandomId();
                    keys.push_back({{"key_id", keyid},
                                    {"digest", Digest(key)},
                                    {"enabled", true},
                                    {"expires_at", input.value("expires_at", 0LL)},
                                    {"created_at", UnixMillis()}});
                    result = {{"api_key", key}, {"key_id", keyid}, {"display_once", true}};
                    status = 201;
                }
                else if (!keytail.empty() && keytail.front() == '/')
                {
                    auto keyid = keytail.substr(1);
                    bool rotate = false;
                    const std::string suffix = "/rotate";
                    if (keyid.size() > suffix.size() &&
                        keyid.compare(keyid.size() - suffix.size(), suffix.size(), suffix) == 0)
                    {
                        rotate = true;
                        keyid.resize(keyid.size() - suffix.size());
                    }
                    auto k = std::find_if(keys.begin(), keys.end(),
                                          [&](const json &x) { return x.at("key_id") == keyid; });
                    if (k == keys.end())
                        return Error(404, "KEY_NOT_FOUND");
                    if (rotate && r.method == "POST")
                    {
                        (*k)["enabled"] = false;
                        const auto key = "mg_" + RandomId(), newid = RandomId();
                        keys.push_back({{"key_id", newid},
                                        {"digest", Digest(key)},
                                        {"enabled", true},
                                        {"expires_at", input.value("expires_at", 0LL)},
                                        {"created_at", UnixMillis()}});
                        result = {{"api_key", key}, {"key_id", newid}, {"display_once", true}};
                        status = 201;
                    }
                    else if (r.method == "DELETE")
                        (*k)["enabled"] = false;
                    else if (r.method == "PUT" || r.method == "PATCH")
                    {
                        for (auto it = input.begin(); it != input.end(); ++it)
                        {
                            if (it.key() != "enabled" && it.key() != "expires_at")
                                return Error(400, "INVALID_KEY_FIELD");
                            (*k)[it.key()] = it.value();
                        }
                    }
                    else
                        return Error(405, "METHOD_NOT_ALLOWED");
                }
                else
                    return Error(404, "NOT_FOUND");
                (*a)["updated_at"] = UnixMillis();
            }
            else
            {
                if (tail.empty() && r.method == "POST")
                {
                    if (!input.contains(idfield) || !input[idfield].is_string())
                        return Error(400, "MISSING_IDENTIFIER");
                    const auto id = input[idfield];
                    if (std::any_of(all.begin(), all.end(),
                                    [&](const json &x) { return x.at(idfield) == id; }))
                        return Error(409, "ALREADY_EXISTS");
                    input["enabled"] = input.value("enabled", true);
                    input["created_at"] = UnixMillis();
                    input["updated_at"] = UnixMillis();
                    if (collection == "agents")
                    {
                        if (input.contains("keys"))
                            return Error(400, "USE_KEY_CREATION_API");
                        input["keys"] = json::array();
                        input["name"] = input.value("name", id.get<std::string>());
                        input["models"] = input.value("models", json::array());
                    }
                    if (collection == "upstreams")
                    {
                        input["timeout_ms"] = input.value("timeout_ms", 60000);
                        input["api_key_env"] = input.value("api_key_env", "");
                    }
                    all.push_back(input);
                    status = 201;
                }
                else if (!tail.empty())
                {
                    auto item = std::find_if(all.begin(), all.end(),
                                             [&](const json &x) { return x.at(idfield) == tail; });
                    if (item == all.end())
                        return Error(404, "NOT_FOUND");
                    if (r.method == "DELETE")
                        (*item)["enabled"] = false;
                    else if (r.method == "PUT" || r.method == "PATCH")
                    {
                        if (input.contains(idfield) && input[idfield] != tail)
                            return Error(400, "IDENTIFIER_IMMUTABLE");
                        if (input.contains("keys"))
                            return Error(400, "USE_KEY_API");
                        for (auto it = input.begin(); it != input.end(); ++it)
                            (*item)[it.key()] = it.value();
                        (*item)["updated_at"] = UnixMillis();
                    }
                    else
                        return Error(405, "METHOD_NOT_ALLOWED");
                }
                else
                    return Error(405, "METHOD_NOT_ALLOWED");
            }
        }
        auto next = Merge(initial_, data);
        for (const auto &u : next.upstreams)
            if (!u.api_key_env.empty() && Env(u.api_key_env).empty())
                return Error(400, "MISSING_UPSTREAM_CREDENTIAL");
        long long version = 0;
        if (!persistence_.Save(Dynamic(next), current->version, version))
            return Error(409, "CONFIG_VERSION_CONFLICT");
        Publish(next, version);
        result["version"] = version;
        result["persistent"] = initial_.mysql.enabled;
        return ok(result, status);
    }
    catch (const json::exception &)
    {
        return Error(400, "INVALID_PARAMETERS");
    }
    catch (const std::invalid_argument &)
    {
        return Error(400, "INVALID_PARAMETERS");
    }
    catch (const std::out_of_range &)
    {
        return Error(400, "INVALID_PARAMETERS");
    }
    catch (...)
    {
        return Error(503, "PERSISTENCE_UNAVAILABLE");
    }
}
} // namespace modelgate
