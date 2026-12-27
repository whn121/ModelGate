#include "Persistence.h"
#include "RequestContext.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <thread>
using namespace modelgate;
using json = nlohmann::json;
json Record(const std::string &id)
{
    return {{"request_id", id},
            {"request_time", UnixMillis()},
            {"agent_id", "batch-test"},
            {"model", "m"},
            {"http_status", 200},
            {"state", "COMPLETED"},
            {"usage", {{"prompt_tokens", 2}, {"completion_tokens", 1}, {"total_tokens", 3}}}};
}
int main()
{
    ModelGateConfig cfg;
    cfg.mysql.enabled = true;
    cfg.mysql.port = 1;
    cfg.mysql.timeout_seconds = 1;
    cfg.audit_queue = 2;
    cfg.audit_batch = 2;
    cfg.audit_retries = 0;
    cfg.audit_shutdown_ms = 100;
    {
        Persistence p(cfg);
        // Direct Save must reject duplicate digests across agents before connecting to MySQL.
        json invalid = json::parse(R"({"models":[],"agents":[],"upstreams":[
            {"name":"u","model":"m","base_url":"http://127.0.0.1:1/v1"}]})");
        for (const auto *id : {"a", "b"})
        {
            json key = {{"key_id", id}, {"digest", std::string(64, 'a')}};
            invalid["agents"].push_back({{"agent_id", id}, {"models", json::array()}, {"keys", {key}}});
        }
        long long version = 0;
        try
        {
            p.Save(invalid, 0, version);
            assert(false);
        }
        catch (const std::invalid_argument &e)
        {
            assert(std::string(e.what()) == "INVALID_KEY_DIGEST" && version == 0);
        }
        for (int i = 0; i < 1000; ++i)
            p.Enqueue(Record(RandomId()));
        assert(p.Stats()["audit_queue_size"].get<int>() <= 2);
        p.Stop();
        assert(p.Stats()["audit_dropped_total"].get<int>() > 0);
        assert(p.Stats()["audit_queue_size"] == 0);
        const auto stats = p.Stats();
        assert(stats["audit_generated_total"] == 1000);
        assert(stats["audit_generated_total"].get<long long>() ==
               stats["audit_enqueued_total"].get<long long>() +
                   stats["audit_queue_full_total"].get<long long>());
        assert(stats["audit_enqueued_total"].get<long long>() ==
               stats["audit_shutdown_dropped_total"].get<long long>() +
                   stats["audit_retry_dropped_total"].get<long long>());
        assert(stats["audit_inflight"] == 0);
        p.Enqueue(Record(RandomId()));
        assert(p.Stats()["audit_after_stop_total"] == 1);
        std::printf("Evidence: generated=%d, dropped=%d, queued_after_stop=%d, inflight_after_stop=%d\n",
                    stats["audit_generated_total"].get<int>(), stats["audit_dropped_total"].get<int>(),
                    stats["audit_queue_size"].get<int>(), stats["audit_inflight"].get<int>());
    }
    if (const char *socket = std::getenv("MODELGATE_TEST_MYSQL_SOCKET"))
    {
        cfg.mysql.host = "localhost";
        cfg.mysql.user = "root";
        cfg.mysql.socket = socket;
        cfg.audit_queue = 32;
        cfg.audit_batch = 8;
        cfg.audit_retries = 1;
        cfg.audit_shutdown_ms = 5000;
        Persistence p(cfg);
        const auto id = RandomId();
        const auto from = UnixMillis();
        p.Enqueue(Record(id));
        p.Enqueue(Record(id)); // at-least-once delivery, one PK row
        p.Stop();
        auto rows = p.Query(false, from, UnixMillis() + 1000, 200, 0);
        int n = 0;
        for (const auto &r : rows)
            if (r["request_id"] == id)
                ++n;
        assert(n == 1);
        Persistence failure(cfg);
        auto malformed = Record(RandomId());
        malformed["state"] = std::string(100, 'x');
        failure.Enqueue(malformed);
        failure.Stop();
        assert(failure.Stats()["audit_write_failed_total"].get<int>() == 2);
        assert(failure.Stats()["audit_dropped_total"] == 1);
        // Recovery after a transaction rollback must not poison subsequent writer connections.
        char directory[] = "/tmp/modelgate-batch-XXXXXX";
        assert(::mkdtemp(directory));
        auto transactional = cfg;
        transactional.wal.enabled = true;
        transactional.wal.directory = directory;
        transactional.wal.sync_ms = 1000;
        transactional.audit_queue = 128;
        transactional.audit_batch = 66;
        transactional.audit_shutdown_ms = 500;
        const auto rollback_id = RandomId();
        const auto bad_usage_id = RandomId();
        {
            Persistence atomic_batch(transactional);
            atomic_batch.Enqueue(Record(rollback_id));
            for (int i = 0; i < 64; ++i)
                atomic_batch.Enqueue(Record(RandomId()));
            auto invalid = Record(bad_usage_id);
            // The first 64-row SQL chunk has executed before this late malformed usage.
            invalid["usage"]["total_tokens"] = "invalid";
            atomic_batch.Enqueue(invalid);
            atomic_batch.Stop();
            assert(atomic_batch.Stats()["audit_write_failed_total"].get<int>() > 0);
            assert(atomic_batch.Stats()["wal_pending_records"] == 66);
            const auto audit_rows = atomic_batch.Query(false, from, UnixMillis() + 1000, 200, 0);
            const auto usage_rows = atomic_batch.Query(true, from, UnixMillis() + 1000, 200, 0);
            for (const auto &row : audit_rows)
                assert(row["request_id"] != rollback_id && row["request_id"] != bad_usage_id);
            for (const auto &row : usage_rows)
                assert(row["request_id"] != rollback_id && row["request_id"] != bad_usage_id);
        }
        std::filesystem::remove_all(directory);
        Persistence recovered(cfg);
        auto good = Record(RandomId());
        recovered.Enqueue(good);
        recovered.Stop();
        assert(recovered.Stats()["audit_write_success_total"] == 1);
    }
}
