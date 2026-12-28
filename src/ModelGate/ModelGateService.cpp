#include "ModelGateService.h"
#include "Metrics/Metrics.h"
#include "UpstreamClient.h"
#include <algorithm>
#include <sstream>
#include <stdexcept>
namespace modelgate
{
using json = nlohmann::json;
namespace
{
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
        c = MergeDynamicConfig(c, stored.at("configuration"));
        version = stored.at("version");
    }
    else if (c.mysql.enabled)
    {
        version = 0;
        if (!persistence_.Save(Dynamic(c), 0, version))
        {
            stored = persistence_.Load();
            c = MergeDynamicConfig(c, stored.at("configuration"));
            version = stored.at("version");
        }
    }
    Publish(c, version);
    if (initial_.dispatch.slots)
        dispatch_ = std::make_unique<DispatchQueue>(initial_.dispatch);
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
        s->router = std::make_shared<UpstreamRegistry>(
            c.upstreams, c.circuit_failures, c.circuit_open_ms, c.half_open_probes,
            c.routing.llama_least_load ? c.routing.sample_stale_ms : 0, c.routing);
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
    if (initial_.routing.llama_least_load)
        load_thread_ = std::thread([this] { LoadLoop(); });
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
    if (load_thread_.joinable())
        load_thread_.join();
    if (dispatch_)
        dispatch_->Stop();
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
void ModelGateService::LoadLoop()
{
    auto wait_until = [this](std::chrono::steady_clock::time_point until)
    {
        std::unique_lock<std::mutex> lock(wait_mutex_);
        wake_.wait_until(lock, until, [this] { return stopping_.load(); });
    };
    while (!stopping_)
    {
        const auto snapshot = SnapshotNow();
        const auto cycle = std::chrono::steady_clock::now();
        std::map<std::pair<std::string, std::string>, std::vector<const UpstreamConfig *>> endpoints;
        for (const auto &upstream : snapshot->config.upstreams)
            if (upstream.enabled)
            {
                auto base = upstream.base_url;
                while (!base.empty() && base.back() == '/')
                    base.pop_back();
                endpoints[{base, upstream.api_key_env}].push_back(&upstream);
            }
        for (const auto &endpoint : endpoints)
        {
            if (stopping_ || SnapshotNow()->router != snapshot->router)
                break;
            const auto &aliases = endpoint.second;
            const auto start = std::chrono::steady_clock::now();
            std::vector<std::uint64_t> epochs;
            epochs.reserve(aliases.size());
            for (const auto *alias : aliases)
                epochs.push_back(snapshot->router->LoadEpoch(alias->name));
            if (const auto sample = UpstreamClient::SampleLlamaLoad(*aliases.front()))
                for (std::size_t i = 0; i < aliases.size(); ++i)
                    snapshot->router->UpdateLoad(aliases[i]->name, *sample, epochs[i]);
            // Bound global scrape pressure even with many upstreams. Slow peers consume
            // the sampling budget and can age out of least-load independently of health.
            wait_until(start + std::chrono::milliseconds(200));
        }
        wait_until(cycle + std::chrono::milliseconds(snapshot->config.routing.sample_interval_ms));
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
                            auto next = MergeDynamicConfig(initial_, stored.at("configuration"));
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
    o << SnapshotNow()->router->RoutingMetrics();
    o << "# TYPE modelgate_pool_queued gauge\n# TYPE modelgate_pool_capacity gauge\n"
         "# TYPE modelgate_pool_queue_peak gauge\n# TYPE modelgate_pool_threads gauge\n"
         "# TYPE modelgate_pool_active gauge\n# TYPE modelgate_pool_rejected_total counter\n"
         "# TYPE modelgate_pool_expired_total counter\n# TYPE modelgate_pool_started_total counter\n"
         "# TYPE modelgate_pool_wait_seconds histogram\n# TYPE modelgate_pool_execution_seconds histogram\n";
    if (pool_metrics_)
        o << pool_metrics_();
    if (dispatch_)
        o << dispatch_->Metrics();
    o << stream_pool_.metricsText();
    if (initial_.async_intents)
    {
        std::lock_guard<std::mutex> lock(work_budget_->mutex);
        o << "modelgate_async_intent_peak " << intent_peak_ << '\n'
          << "modelgate_async_intent_shared_total " << shared_intents_ << '\n'
          << "modelgate_async_intent_borrowed " << work_budget_->borrowed << '\n'
          << "modelgate_async_intent_shared_peak " << work_budget_->peak << '\n';
        o << "modelgate_async_intent_active " << intent_active_ << '\n'
          << "modelgate_async_intent_batches_total " << intent_batches_ << '\n'
          << "modelgate_async_intent_helped_total " << intent_helped_ << '\n'
          << "modelgate_async_intent_submitted_total " << intent_submitted_ << '\n'
          << "modelgate_async_intent_unconfirmed_total " << intent_unconfirmed_ << '\n';
    }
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
        auto next = MergeDynamicConfig(initial_, data);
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
