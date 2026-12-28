#pragma once
#include <cstdint>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>
namespace modelgate
{
inline constexpr std::size_t MaxDynamicConfigBytes = 2 * 1024 * 1024;
struct Limits
{
    int rpm = 0, tpm = 0, concurrency = 0;
};
struct UpstreamConfig
{
    std::string name, model, base_url, api_key_env;
    long timeout_ms = 60000;
    bool enabled = true;
    std::uint64_t circuit_epoch = 0;
    int weight = 1;
    std::string served_model{};
};
struct ModelGateConfig
{
    std::string listen_host = "127.0.0.1";
    int listen_port = 8080, io_threads = 2, work_threads = 4, stream_threads = 4;
    int control_threads = 2, control_queue = 32, control_timeout_ms = 1000;
    int config_poll_ms = 500, config_stale_ms = 5000;
    int auth_failures_per_minute = 120, auth_source_capacity = 4096;
    int work_queue = 128, stream_queue = 32, queue_timeout_ms = 2000;
    int batch_threads = 1, batch_admission_limit = 0, batch_concurrency = 0, batch_tpm_limit = 0;
    struct Dispatch
    {
        int slots = 0, queue = 0, service_ms = 0, aging_ms = 500;
        bool fair = false;
    } dispatch;
    int send_global_bytes = 0, send_tenant_bytes = 0;
    bool usage_ledger = false;
    bool async_intents = false;
    // Taken from work_queue, including collecting and in-flight requests.
    static constexpr int intent_capacity = 48;
    int idempotency_retention_hours = 0; // From confirmed completion; zero retains indefinitely.
    int idempotency_cleanup_batch = 0;   // Per replica per second; zero disables cleanup.
    bool stream_async = false; // Opt-in libcurl multi transport.
    int stream_admission_limit = 0; // Per instance, before shared quota; zero disables.
    int health_interval_ms = 3000, rpm_limit = 0, tpm_limit = 0, max_concurrency = 0;
    int request_timeout_ms = 60000, slow_client_timeout_ms = 5000;
    int receive_timeout_ms = 10000, rpm_burst = 1;
    std::size_t request_max_bytes = 1024 * 1024, response_max_bytes = 8 * 1024 * 1024,
                send_high_bytes = 256 * 1024;
    bool auth_enabled = true, retry_http_errors = false;
    std::string log_path = "modelgate.log", log_level = "INFO";
    std::string admin_key_env = "MODELGATE_ADMIN_KEY";
    int retry_attempts = 2, circuit_failures = 3, circuit_open_ms = 5000, half_open_probes = 1;
    struct Routing
    {
        bool llama_least_load = false, pressure = false;
        int queue_weight = 1, running_weight = 1, pressure_weight = 1;
        bool require_kv = false;
        int sample_interval_ms = 1000, sample_stale_ms = 5000;
    } routing;
    Limits agent_defaults;
    nlohmann::json agents = nlohmann::json::array(), models = nlohmann::json::array();
    struct Redis
    {
        bool enabled = false;
        std::string host = "127.0.0.1", password_env, prefix = "modelgate";
        int pool_size = 4, pool_wait_ms = 100, renew_batch = 32;
        int port = 6379, db = 0, timeout_ms = 300, lease_ms = 10000;
    } redis;
    struct Mysql
    {
        bool enabled = false;
        std::string host = "127.0.0.1", user = "modelgate", password_env = "MODELGATE_MYSQL_PASSWORD",
                    database = "modelgate", socket;
        int port = 3306, timeout_seconds = 2;
    } mysql;
    struct Wal
    {
        bool enabled = false;
        std::string directory = "data/audit-wal";
        int sync_ms = 50;
        std::size_t segment_bytes = 4 * 1024 * 1024, max_bytes = 256 * 1024 * 1024;
    } wal;
    int audit_queue = 4096, audit_batch = 64, audit_retries = 3, audit_shutdown_ms = 5000;
    std::vector<UpstreamConfig> upstreams;
};
bool LoadConfig(const std::string &, ModelGateConfig &, std::string &);
bool ParseConfig(const nlohmann::json &, ModelGateConfig &, std::string &);
bool ValidateConfig(const ModelGateConfig &, std::string &);
ModelGateConfig MergeDynamicConfig(const ModelGateConfig &, const nlohmann::json &);
nlohmann::json ConfigJson(const ModelGateConfig &);
Limits ReadLimits(const nlohmann::json &, Limits defaults = {});
} // namespace modelgate
