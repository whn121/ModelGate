#include "ModelGateConfig.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <functional>
#include <limits>
#include <set>
#include <string>

namespace modelgate
{
using json = nlohmann::json;

namespace
{
bool valid_url(const std::string &url)
{
    const std::string http = "http://";
    const std::string https = "https://";
    std::string rest;
    if (url.rfind(http, 0) == 0)
        rest = url.substr(http.size());
    else if (url.rfind(https, 0) == 0)
        rest = url.substr(https.size());
    else
        return false;
    if (rest.empty() || rest.front() == '/')
        return false;

    const auto authority_end = rest.find_first_of("/?#");
    const std::string authority = rest.substr(0, authority_end);
    if (authority.empty() || authority.find('@') != std::string::npos)
        return false;

    std::string host;
    std::string port;
    if (authority.front() == '[')
    {
        const auto close = authority.find(']');
        if (close == std::string::npos || close == 1)
            return false;
        host = authority.substr(1, close - 1);
        if (close + 1 < authority.size())
        {
            if (authority[close + 1] != ':')
                return false;
            port = authority.substr(close + 2);
        }
    }
    else
    {
        const auto colon = authority.rfind(':');
        if (colon == std::string::npos)
        {
            host = authority;
        }
        else
        {
            host = authority.substr(0, colon);
            port = authority.substr(colon + 1);
            if (port.empty())
                return false;
        }
    }
    if (host.empty())
        return false;
    if (std::any_of(host.begin(), host.end(),
                    [](unsigned char c) { return std::isspace(c) != 0 || c == '/' || c == '?' || c == '#'; }))
        return false;
    if (authority.front() != '[' && host.find(':') != std::string::npos)
        return false;
    if (!port.empty())
    {
        if (!std::all_of(port.begin(), port.end(), [](unsigned char c) { return std::isdigit(c) != 0; }))
            return false;
        const int value = std::stoi(port);
        if (value <= 0 || value > 65535)
            return false;
    }
    return true;
}
} // namespace

Limits ReadLimits(const json &j, Limits d)
{
    if (!j.is_object())
        throw std::invalid_argument("INVALID_LIMITS");
    for (auto field : {"rpm", "tpm", "concurrency"})
        if (j.contains(field) &&
            (!j[field].is_number_integer() || j[field] < 0 || j[field] > std::numeric_limits<int>::max()))
            throw std::invalid_argument("INVALID_LIMITS");
    d.rpm = j.value("rpm", d.rpm);
    d.tpm = j.value("tpm", d.tpm);
    d.concurrency = j.value("concurrency", d.concurrency);
    if (d.rpm < 0 || d.tpm < 0 || d.concurrency < 0)
        throw std::invalid_argument("INVALID_LIMITS");
    return d;
}
bool ValidateConfig(const ModelGateConfig &c, std::string &error)
{
    auto bad = [&](const char *e)
    {
        error = e;
        return false;
    };
    if (c.receive_timeout_ms < 100 || c.receive_timeout_ms > 3600000 || c.rpm_burst < 1 ||
        c.rpm_burst > 1000000)
        return bad("INVALID_TRAFFIC_TIMING");
    if (c.control_threads < 1 || c.control_threads > 16 || c.control_queue < 1 || c.control_queue > 4096 ||
        c.control_timeout_ms < 10 || c.control_timeout_ms > 60000 || c.config_poll_ms < 50 ||
        c.config_poll_ms > 60000 || c.config_stale_ms < c.config_poll_ms || c.config_stale_ms > 3600000)
        return bad("INVALID_CONTROL_CONFIG");
    if (c.auth_failures_per_minute < 1 || c.auth_failures_per_minute > 100000 ||
        c.auth_source_capacity < 16 || c.auth_source_capacity > 65536)
        return bad("INVALID_AUTH_PROTECTION");
    if (c.redis.pool_size < 1 || c.redis.pool_size > 32 || c.redis.pool_wait_ms < 1 ||
        c.redis.pool_wait_ms > 2000 || c.redis.renew_batch < 1 || c.redis.renew_batch > 128)
        return bad("INVALID_REDIS_POOL");
    if (c.wal.sync_ms < 0 || c.wal.sync_ms > 1000 || c.wal.segment_bytes < 1024 ||
        c.wal.segment_bytes > 64 * 1024 * 1024 || c.wal.max_bytes < c.wal.segment_bytes ||
        c.wal.max_bytes > 1024ULL * 1024 * 1024 ||
        (c.wal.enabled && (!c.mysql.enabled || c.wal.directory.empty())))
        return bad("INVALID_WAL");
    if (c.listen_host.empty())
        return bad("INVALID_LISTEN_HOST");
    if (c.listen_port < 1 || c.listen_port > 65535)
        return bad("INVALID_LISTEN_PORT");
    if (c.io_threads < 1 || c.io_threads > 256 || c.work_threads < 1 || c.work_threads > 256 ||
        c.stream_threads < 1 || c.stream_threads > 256)
        return bad("INVALID_THREAD_COUNT");
    if (c.health_interval_ms < 200 || c.health_interval_ms > 3600000)
        return bad("INVALID_HEALTH_INTERVAL");
    const auto &d = c.dispatch;
    if (d.slots < 0 || d.slots > 64 || d.queue < 0 || d.queue > 4096 || d.service_ms < 0 ||
        d.service_ms > 3600000 || d.aging_ms < 1 || d.aging_ms > 3600000 ||
        (!d.slots && (d.fair || d.queue || d.service_ms)) || (d.fair && (!d.queue || !c.auth_enabled)))
        return bad("INVALID_DISPATCH");
    if ((c.send_global_bytes || c.send_tenant_bytes) &&
        (c.send_tenant_bytes < 32768 || c.send_global_bytes < c.send_tenant_bytes))
        return bad("INVALID_SEND_BUDGET");
    for (int weight : {c.routing.queue_weight, c.routing.running_weight, c.routing.pressure_weight})
        if (weight < 1 || weight > 1000)
            return bad("INVALID_ROUTING_WEIGHT");
    if (c.routing.sample_interval_ms < 500 || c.routing.sample_interval_ms > 60000 ||
        c.routing.sample_stale_ms < 2 * c.routing.sample_interval_ms || c.routing.sample_stale_ms > 300000)
        return bad("INVALID_ROUTING_SAMPLE_INTERVAL");
    if (c.batch_threads < 1 || c.batch_threads > 64 || c.batch_admission_limit < 0 ||
        c.batch_concurrency < 0 || ((c.batch_admission_limit == 0) != (c.batch_concurrency == 0)) ||
        (c.batch_concurrency &&
         (!c.auth_enabled || !c.stream_async || c.batch_admission_limit >= c.stream_admission_limit ||
          c.batch_concurrency >= c.max_concurrency)))
        return bad("INVALID_BATCH_ISOLATION");
    if (c.batch_tpm_limit < 0 ||
        (c.batch_tpm_limit && (!c.batch_concurrency || c.batch_tpm_limit >= c.tpm_limit)))
        return bad("INVALID_BATCH_TPM_LIMIT");
    if (c.idempotency_cleanup_batch < 0 || c.idempotency_cleanup_batch > 500)
        return bad("INVALID_IDEMPOTENCY_CLEANUP_BATCH");
    if (c.idempotency_retention_hours != 0 &&
        (c.idempotency_retention_hours < 24 || c.idempotency_retention_hours > 8760))
        return bad("INVALID_IDEMPOTENCY_RETENTION");
    if (c.async_intents && (!c.usage_ledger || !c.stream_async || c.stream_threads < 2 ||
                            c.work_queue <= c.intent_capacity || c.dispatch.slots))
        return bad("INVALID_ASYNC_INTENTS");
    if (c.usage_ledger && (!c.mysql.enabled || c.retry_http_errors))
        return bad("USAGE_LEDGER_REQUIRES_MYSQL_AND_SAFE_RETRIES");
    if (c.stream_async && (c.stream_admission_limit == 0 || c.send_high_bytes < 32768))
        return bad("INVALID_ASYNC_STREAM_LIMITS");
    if (c.stream_admission_limit < 0 || c.stream_admission_limit > 65536)
        return bad("INVALID_STREAM_ADMISSION_LIMIT");
    if (c.rpm_limit < 0 || c.tpm_limit < 0 || c.max_concurrency < 0)
        return bad("INVALID_LIMIT");
    if (c.work_queue < 1 || c.stream_queue < 1 || c.work_queue > 65536 || c.stream_queue > 65536 ||
        c.queue_timeout_ms < 1 || c.request_timeout_ms < 1 || c.request_timeout_ms > 3600000 ||
        c.slow_client_timeout_ms < 1)
        return bad("INVALID_QUEUE_TIMEOUT");
    if (c.request_max_bytes < 1 || c.request_max_bytes > 1024 * 1024 || c.response_max_bytes < 1024 ||
        c.response_max_bytes > 64 * 1024 * 1024 || c.send_high_bytes < 16384 ||
        c.send_high_bytes > 8 * 1024 * 1024)
        return bad("INVALID_BUFFER_LIMIT");
    if (c.retry_attempts < 1 || c.retry_attempts > 8 || c.circuit_failures < 1 || c.circuit_open_ms < 200 ||
        c.half_open_probes < 1 || c.half_open_probes > 16)
        return bad("INVALID_CIRCUIT");
    if (c.redis.port < 1 || c.redis.port > 65535 || c.redis.db < 0 || c.redis.db > 15 ||
        c.redis.prefix.empty() ||
        c.redis.prefix.find_first_not_of(
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos ||
        c.redis.timeout_ms < 10 || c.redis.timeout_ms > 2000 || c.redis.lease_ms < 1000 ||
        c.redis.lease_ms > 60000)
        return bad("INVALID_REDIS");
    if (c.mysql.port < 1 || c.mysql.port > 65535 || c.mysql.timeout_seconds < 1 ||
        c.mysql.timeout_seconds > 10 || c.mysql.database.empty())
        return bad("INVALID_MYSQL");
    if (c.audit_queue < 1 || c.audit_queue > 1000000 || c.audit_batch < 1 || c.audit_batch > 1000 ||
        c.audit_retries < 0 || c.audit_retries > 10 || c.audit_shutdown_ms < 0 || c.audit_shutdown_ms > 60000)
        return bad("INVALID_AUDIT");
    if (c.log_path.empty() || (c.log_level != "INFO" && c.log_level != "WARN" && c.log_level != "ERROR"))
        return bad("INVALID_LOGGING");
    if (c.upstreams.empty())
        return bad("NO_UPSTREAMS");
    std::set<std::string> names;
    auto id = [](const std::string &v)
    {
        return !v.empty() && v.size() <= 128 &&
               v.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-:/") ==
                   std::string::npos;
    };
    for (const auto &u : c.upstreams)
    {
        if (!id(u.name) || !id(u.model) || u.timeout_ms <= 0 || u.timeout_ms > 3600000)
            return bad("INVALID_UPSTREAM");
        if (u.weight < 1 || u.weight > 100 || (!u.served_model.empty() && !id(u.served_model)))
            return bad("INVALID_UPSTREAM_ROUTING");
        if (!valid_url(u.base_url) || u.base_url.find_first_of("\r\n\t ?#") != std::string::npos)
            return bad("INVALID_UPSTREAM_URL");
        if (!names.insert(u.name).second)
            return bad("DUPLICATE_UPSTREAM_NAME");
    }
    try
    {
        std::function<bool(const json &)> secret = [](const json &) { return false; };
        secret = [&](const json &value)
        {
            if (value.is_object())
                for (auto it = value.begin(); it != value.end(); ++it)
                {
                    if (it.key() == "api_key" || it.key() == "password" || it.key() == "authorization" ||
                        it.key() == "secret")
                        return true;
                    if (secret(it.value()))
                        return true;
                }
            if (value.is_array())
                for (const auto &v : value)
                    if (secret(v))
                        return true;
            return false;
        };
        if (secret(c.agents) || secret(c.models))
            return bad("PLAINTEXT_CREDENTIAL_FORBIDDEN");
        if (!c.agents.is_array() || !c.models.is_array())
            return bad("INVALID_METADATA");
        names.clear();
        std::set<std::string> digests, key_ids;
        for (const auto &a : c.agents)
        {
            if (!id(a.at("agent_id").get<std::string>()) ||
                !names.insert(a.at("agent_id").get<std::string>()).second || a.value("name", "").size() > 256)
                return bad("INVALID_AGENT");
            if (a.value("token_weight", 1) < 1 || a.value("token_weight", 1) > 100)
                return bad("INVALID_TOKEN_WEIGHT");
            (void)a.value("enabled", true);
            auto cls = a.value("traffic_class", std::string("online"));
            if (cls != "online" && (cls != "batch" || !c.batch_concurrency))
                return bad("INVALID_TRAFFIC_CLASS");
            ReadLimits(a.value("limits", json::object()), c.agent_defaults);
            if (!a.at("models").is_array() || !a.at("keys").is_array())
                return bad("INVALID_AGENT");
            for (const auto &m : a.at("models"))
                if (!m.is_string() || !id(m.get<std::string>()))
                    return bad("INVALID_AGENT_MODELS");
            if (a.contains("model_limits") && !a["model_limits"].is_object())
                return bad("INVALID_MODEL_LIMITS");
            if (a.contains("model_limits"))
                for (auto it = a["model_limits"].begin(); it != a["model_limits"].end(); ++it)
                    ReadLimits(it.value());
            for (const auto &k : a.at("keys"))
            {
                const auto d = k.at("digest").get<std::string>();
                if (!id(k.at("key_id").get<std::string>()) ||
                    !key_ids.insert(k.at("key_id").get<std::string>()).second || d.size() != 64 ||
                    d.find_first_not_of("0123456789abcdef") != std::string::npos || !digests.insert(d).second)
                    return bad("INVALID_KEY_DIGEST");
                (void)k.value("enabled", true);
                if (k.contains("expires_at") &&
                    (!k["expires_at"].is_number_integer() || k["expires_at"] < 0 ||
                     k["expires_at"] > std::numeric_limits<long long>::max()))
                    return bad("INVALID_KEY_EXPIRY");
            }
        }
        names.clear();
        for (const auto &m : c.models)
        {
            const auto name = m.at("name").get<std::string>();
            if (!id(name) || !names.insert(name).second)
                return bad("INVALID_MODEL");
            (void)m.value("enabled", true);
            for (auto key : {"max_completion_tokens", "context_tokens"})
                if (m.contains(key) && (!m[key].is_number_integer() || m[key] < 1 || m[key] > 1000000000))
                    return bad("INVALID_MODEL_TOKEN_POLICY");
            if (m.contains("max_completion_tokens") && m.contains("context_tokens") &&
                m["max_completion_tokens"] > m["context_tokens"])
                return bad("INVALID_MODEL_TOKEN_POLICY");
        }
    }
    catch (...)
    {
        return bad("INVALID_METADATA");
    }
    auto dynamic_bytes =
        json{{"agents", c.agents}, {"models", c.models}, {"upstreams", ConfigJson(c)["upstreams"]}}
            .dump()
            .size();
    if (dynamic_bytes > MaxDynamicConfigBytes - 4096)
        return bad("CONFIG_TOO_LARGE");
    return true;
}
bool ParseConfig(const json &r, ModelGateConfig &out, std::string &error)
{
    try
    {
        // Reject narrowing, floating-point coercion and overflow before typed extraction.
        const std::set<std::string> integer_fields = {"port",
                                                      "io_threads",
                                                      "work_threads",
                                                      "stream_threads",
                                                      "work_queue",
                                                      "stream_queue",
                                                      "stream_admission_limit",
                                                      "batch_admission_limit",
                                                      "batch_threads",
                                                      "batch_concurrency",
                                                      "batch_tpm_limit",
                                                      "weight",
                                                      "queue_timeout_ms",
                                                      "health_interval_ms",
                                                      "sample_interval_ms",
                                                      "sample_stale_ms",
                                                      "rpm_limit",
                                                      "tpm_limit",
                                                      "max_concurrency",
                                                      "request_timeout_ms",
                                                      "receive_timeout_ms",
                                                      "rpm_burst",
                                                      "slow_client_timeout_ms",
                                                      "request_max_bytes",
                                                      "response_max_bytes",
                                                      "send_high_bytes",
                                                      "send_tenant_bytes", "send_global_bytes",
                                                      "dispatch_slots", "dispatch_queue", "service_ms",
                                                      "aging_ms", "token_weight", "queue_weight",
                                                      "running_weight", "pressure_weight",
                                                      "retry_attempts",
                                                      "circuit_failures",
                                                      "circuit_open_ms",
                                                      "half_open_probes",
                                                      "db",
                                                      "timeout_ms",
                                                      "lease_ms",
                                                      "idempotency_retention_hours",
                                                      "idempotency_cleanup_batch",
                                                      "timeout_seconds",
                                                      "queue",
                                                      "batch",
                                                      "retries",
                                                      "shutdown_ms",
                                                      "control_threads",
                                                      "control_queue",
                                                      "control_timeout_ms",
                                                      "config_poll_ms",
                                                      "poll_ms",
                                                      "stale_ms",
                                                      "config_stale_ms",
                                                      "failures_per_minute",
                                                      "source_capacity",
                                                      "pool_size",
                                                      "pool_wait_ms",
                                                      "renew_batch",
                                                      "sync_ms",
                                                      "segment_bytes",
                                                      "max_bytes"};
        std::function<void(const json &)> check = [&](const json &v)
        {
            if (v.is_array())
            {
                for (const auto &e : v)
                    check(e);
                return;
            }
            if (!v.is_object())
                return;
            for (auto it = v.begin(); it != v.end(); ++it)
            {
                if (integer_fields.count(it.key()) &&
                    (!it->is_number_integer() || *it < std::numeric_limits<int>::min() ||
                     *it > std::numeric_limits<int>::max()))
                    throw std::invalid_argument("INVALID_CONFIG_INTEGER");
                check(it.value());
            }
        };
        check(r);
        ModelGateConfig c;
        const auto &l = r.at("listen");
        c.listen_host = l.value("host", c.listen_host);
        c.listen_port = l.value("port", c.listen_port);
        c.io_threads = l.value("io_threads", c.io_threads);
        c.work_threads = l.value("work_threads", c.work_threads);
        c.stream_threads = l.value("stream_threads", c.stream_threads);
        c.control_threads = l.value("control_threads", c.control_threads);
        c.control_queue = l.value("control_queue", c.control_queue);
        c.control_timeout_ms = l.value("control_timeout_ms", c.control_timeout_ms);
        const auto routing = r.value("routing", json::object());
        const auto policy = routing.value("policy", std::string("weighted_round_robin"));
        if (policy != "weighted_round_robin" && policy != "llama_least_load" && policy != "llama_pressure")
            throw std::invalid_argument("INVALID_ROUTING_POLICY");
        c.routing.pressure = policy == "llama_pressure";
        c.routing.llama_least_load = policy == "llama_least_load" || c.routing.pressure;
        c.routing.queue_weight = routing.value("queue_weight", 1);
        c.routing.running_weight = routing.value("running_weight", 1);
        c.routing.pressure_weight = routing.value("pressure_weight", 1);
        c.routing.require_kv = routing.value("require_kv", false);
        c.routing.sample_interval_ms = routing.value("sample_interval_ms", c.routing.sample_interval_ms);
        c.routing.sample_stale_ms = routing.value("sample_stale_ms", c.routing.sample_stale_ms);
        auto sync = r.value("config_sync", json::object());
        c.config_poll_ms = sync.value("poll_ms", c.config_poll_ms);
        c.config_stale_ms = sync.value("stale_ms", c.config_stale_ms);
        c.work_queue = l.value("work_queue", c.work_queue);
        c.stream_queue = l.value("stream_queue", c.stream_queue);
        c.batch_threads = l.value("batch_threads", c.batch_threads);
        c.batch_admission_limit = l.value("batch_admission_limit", c.batch_admission_limit);
        c.stream_async = l.value("stream_async", c.stream_async);
        c.stream_admission_limit = l.value("stream_admission_limit", c.stream_admission_limit);
        c.queue_timeout_ms = l.value("queue_timeout_ms", c.queue_timeout_ms);
        c.health_interval_ms = l.value("health_interval_ms", c.health_interval_ms);
        c.rpm_limit = l.value("rpm_limit", 0);
        c.tpm_limit = l.value("tpm_limit", 0);
        c.max_concurrency = l.value("max_concurrency", 0);
        const auto t = r.value("traffic", json::object());
        c.batch_concurrency = t.value("batch_concurrency", c.batch_concurrency);
        c.batch_tpm_limit = t.value("batch_tpm_limit", c.batch_tpm_limit);
        c.receive_timeout_ms = t.value("receive_timeout_ms", c.receive_timeout_ms);
        c.rpm_burst = t.value("rpm_burst", c.rpm_burst);
        c.request_timeout_ms = t.value("request_timeout_ms", c.request_timeout_ms);
        c.slow_client_timeout_ms = t.value("slow_client_timeout_ms", c.slow_client_timeout_ms);
        c.request_max_bytes = t.value("request_max_bytes", c.request_max_bytes);
        c.response_max_bytes = t.value("response_max_bytes", c.response_max_bytes);
        c.dispatch.slots = t.value("dispatch_slots", 0);
        c.dispatch.queue = t.value("dispatch_queue", 0);
        c.dispatch.service_ms = t.value("service_ms", 0);
        c.dispatch.aging_ms = t.value("aging_ms", 500);
        c.dispatch.fair = t.value("token_fair", false);
        c.send_global_bytes = t.value("send_global_bytes", 0);
        c.send_tenant_bytes = t.value("send_tenant_bytes", 0);
        c.send_high_bytes = t.value("send_high_bytes", c.send_high_bytes);
        c.retry_http_errors = t.value("retry_http_errors", false);
        c.retry_attempts = t.value("retry_attempts", c.retry_attempts);
        c.circuit_failures = t.value("circuit_failures", c.circuit_failures);
        c.circuit_open_ms = t.value("circuit_open_ms", c.circuit_open_ms);
        c.half_open_probes = t.value("half_open_probes", c.half_open_probes);
        auto logging = r.value("logging", json::object());
        c.log_path = logging.value("path", c.log_path);
        c.log_level = logging.value("level", c.log_level);
        c.agent_defaults = ReadLimits(t.value("agent_defaults", json::object()));
        const auto a = r.value("auth", json::object());
        c.auth_failures_per_minute = a.value("failures_per_minute", c.auth_failures_per_minute);
        c.auth_source_capacity = a.value("source_capacity", c.auth_source_capacity);
        c.auth_enabled = a.value("enabled", true);
        c.admin_key_env = a.value("admin_key_env", c.admin_key_env);
        c.agents = r.value("agents", json::array());
        c.models = r.value("models", json::array());
        for (const auto &u : r.at("upstreams"))
            c.upstreams.push_back({u.at("name"), u.at("model"), u.at("base_url"), u.value("api_key_env", ""),
                                   u.value("timeout_ms", 60000L), u.value("enabled", true), 0,
                                   u.value("weight", 1), u.value("served_model", std::string{})});
        const auto redis = r.value("redis", json::object());
        c.redis.pool_size = redis.value("pool_size", c.redis.pool_size);
        c.redis.pool_wait_ms = redis.value("pool_wait_ms", c.redis.pool_wait_ms);
        c.redis.renew_batch = redis.value("renew_batch", c.redis.renew_batch);
        c.redis.enabled = redis.value("enabled", false);
        c.redis.host = redis.value("host", c.redis.host);
        c.redis.port = redis.value("port", c.redis.port);
        c.redis.db = redis.value("db", 0);
        c.redis.prefix = redis.value("prefix", c.redis.prefix);
        c.redis.password_env = redis.value("password_env", "");
        c.redis.timeout_ms = redis.value("timeout_ms", c.redis.timeout_ms);
        c.redis.lease_ms = redis.value("lease_ms", c.redis.lease_ms);
        if (redis.value("failure_policy", std::string("deny")) != "deny")
            throw std::invalid_argument("REDIS_FAILURE_POLICY_MUST_DENY");
        const auto db = r.value("mysql", json::object());
        c.mysql.enabled = db.value("enabled", false);
        c.mysql.host = db.value("host", c.mysql.host);
        c.mysql.port = db.value("port", c.mysql.port);
        c.mysql.user = db.value("user", c.mysql.user);
        c.mysql.password_env = db.value("password_env", c.mysql.password_env);
        c.mysql.database = db.value("database", c.mysql.database);
        c.mysql.socket = db.value("socket", "");
        c.mysql.timeout_seconds = db.value("timeout_seconds", c.mysql.timeout_seconds);
        const auto audit = r.value("audit", json::object());
        auto wal = audit.value("wal", json::object());
        c.wal.enabled = wal.value("enabled", false);
        c.wal.directory = wal.value("directory", c.wal.directory);
        c.wal.sync_ms = wal.value("sync_ms", c.wal.sync_ms);
        c.wal.segment_bytes = wal.value("segment_bytes", c.wal.segment_bytes);
        c.wal.max_bytes = wal.value("max_bytes", c.wal.max_bytes);
        c.async_intents = audit.value("async_intents", false);
        c.usage_ledger = audit.value("usage_ledger", c.usage_ledger);
        c.idempotency_retention_hours = audit.value("idempotency_retention_hours", 0);
        c.idempotency_cleanup_batch = audit.value("idempotency_cleanup_batch", 0);
        c.audit_queue = audit.value("queue", c.audit_queue);
        c.audit_batch = audit.value("batch", c.audit_batch);
        c.audit_retries = audit.value("retries", c.audit_retries);
        c.audit_shutdown_ms = audit.value("shutdown_ms", c.audit_shutdown_ms);
        if (!ValidateConfig(c, error))
            return false;
        out = std::move(c);
        return true;
    }
    catch (...)
    {
        error = "CONFIG_PARSE_ERROR";
        return false;
    }
}
bool LoadConfig(const std::string &p, ModelGateConfig &out, std::string &error)
{
    try
    {
        std::ifstream f(p);
        if (!f)
        {
            error = "CONFIG_NOT_FOUND";
            return false;
        }
        json r;
        f >> r;
        return ParseConfig(r, out, error);
    }
    catch (...)
    {
        error = "CONFIG_PARSE_ERROR";
        return false;
    }
}
ModelGateConfig MergeDynamicConfig(const ModelGateConfig &c, const json &d)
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
json ConfigJson(const ModelGateConfig &c)
{
    json u = json::array();
    for (const auto &v : c.upstreams)
        u.push_back({{"name", v.name},
                     {"model", v.model},
                     {"base_url", v.base_url},
                     {"api_key_env", v.api_key_env},
                     {"timeout_ms", v.timeout_ms},
                     {"enabled", v.enabled},
                     {"weight", v.weight},
                     {"served_model", v.served_model}});
    json routing = {{"policy", c.routing.llama_least_load ? "llama_least_load" : "weighted_round_robin"},
                    {"sample_interval_ms", c.routing.sample_interval_ms},
                    {"sample_stale_ms", c.routing.sample_stale_ms}};
    // Preserve the legacy policy projection; only pressure mode consumes these knobs.
    if (c.routing.pressure)
    {
        routing["policy"] = "llama_pressure";
        routing["queue_weight"] = c.routing.queue_weight;
        routing["running_weight"] = c.routing.running_weight;
        routing["pressure_weight"] = c.routing.pressure_weight;
        routing["require_kv"] = c.routing.require_kv;
    }
    return {{"listen",
             {{"host", c.listen_host},
              {"port", c.listen_port},
              {"io_threads", c.io_threads},
              {"work_threads", c.work_threads},
              {"stream_threads", c.stream_threads},
              {"control_threads", c.control_threads},
              {"control_queue", c.control_queue},
              {"control_timeout_ms", c.control_timeout_ms},
              {"work_queue", c.work_queue},
              {"stream_queue", c.stream_queue},
              {"stream_admission_limit", c.stream_admission_limit},
              {"stream_async", c.stream_async},
              {"batch_threads", c.batch_threads},
              {"batch_admission_limit", c.batch_admission_limit},
              {"queue_timeout_ms", c.queue_timeout_ms},
              {"health_interval_ms", c.health_interval_ms},
              {"rpm_limit", c.rpm_limit},
              {"tpm_limit", c.tpm_limit},
              {"max_concurrency", c.max_concurrency}}},
            {"traffic",
             {{"request_timeout_ms", c.request_timeout_ms},
              {"batch_concurrency", c.batch_concurrency},
              {"batch_tpm_limit", c.batch_tpm_limit},
              {"receive_timeout_ms", c.receive_timeout_ms},
              {"rpm_burst", c.rpm_burst},
              {"slow_client_timeout_ms", c.slow_client_timeout_ms},
              {"request_max_bytes", c.request_max_bytes},
              {"response_max_bytes", c.response_max_bytes},
              {"send_high_bytes", c.send_high_bytes},
              {"send_global_bytes", c.send_global_bytes},
              {"send_tenant_bytes", c.send_tenant_bytes},
              {"dispatch_slots", c.dispatch.slots},
              {"dispatch_queue", c.dispatch.queue},
              {"service_ms", c.dispatch.service_ms},
              {"aging_ms", c.dispatch.aging_ms},
              {"token_fair", c.dispatch.fair},
              {"retry_http_errors", c.retry_http_errors},
              {"retry_attempts", c.retry_attempts},
              {"circuit_failures", c.circuit_failures},
              {"circuit_open_ms", c.circuit_open_ms},
              {"half_open_probes", c.half_open_probes},
              {"agent_defaults",
               {{"rpm", c.agent_defaults.rpm},
                {"tpm", c.agent_defaults.tpm},
                {"concurrency", c.agent_defaults.concurrency}}}}},
            {"routing", routing},
            {"config_sync", {{"poll_ms", c.config_poll_ms}, {"stale_ms", c.config_stale_ms}}},
            {"logging", {{"path", c.log_path}, {"level", c.log_level}}},
            {"auth",
             {{"enabled", c.auth_enabled},
              {"admin_key_env", c.admin_key_env},
              {"failures_per_minute", c.auth_failures_per_minute},
              {"source_capacity", c.auth_source_capacity}}},
            {"agents", c.agents},
            {"models", c.models},
            {"upstreams", u},
            {"redis",
             {{"enabled", c.redis.enabled},
              {"host", c.redis.host},
              {"port", c.redis.port},
              {"db", c.redis.db},
              {"prefix", c.redis.prefix},
              {"password_env", c.redis.password_env},
              {"timeout_ms", c.redis.timeout_ms},
              {"lease_ms", c.redis.lease_ms},
              {"pool_size", c.redis.pool_size},
              {"pool_wait_ms", c.redis.pool_wait_ms},
              {"renew_batch", c.redis.renew_batch},
              {"failure_policy", "deny"}}},
            {"mysql",
             {{"enabled", c.mysql.enabled},
              {"host", c.mysql.host},
              {"port", c.mysql.port},
              {"user", c.mysql.user},
              {"password_env", c.mysql.password_env},
              {"database", c.mysql.database},
              {"socket", c.mysql.socket},
              {"timeout_seconds", c.mysql.timeout_seconds}}},
            {"audit",
             {{"wal",
               {{"enabled", c.wal.enabled},
                {"directory", c.wal.directory},
                {"sync_ms", c.wal.sync_ms},
                {"segment_bytes", c.wal.segment_bytes},
                {"max_bytes", c.wal.max_bytes}}},
              {"usage_ledger", c.usage_ledger},
              {"async_intents", c.async_intents},
              {"idempotency_retention_hours", c.idempotency_retention_hours},
              {"idempotency_cleanup_batch", c.idempotency_cleanup_batch},
              {"queue", c.audit_queue},
              {"batch", c.audit_batch},
              {"retries", c.audit_retries},
              {"shutdown_ms", c.audit_shutdown_ms}}}};
}
} // namespace modelgate
