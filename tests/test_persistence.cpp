#include "Persistence.h"
#include "RequestContext.h"
#include <cassert>
#include <cstdlib>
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
        for (int i = 0; i < 1000; ++i)
            p.Enqueue(Record(RandomId()));
        assert(p.Stats()["audit_queue_size"].get<int>() <= 2);
        p.Stop();
        assert(p.Stats()["audit_dropped_total"].get<int>() > 0);
        assert(p.Stats()["audit_queue_size"] == 0);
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
        Persistence recovered(cfg);
        auto good = Record(RandomId());
        recovered.Enqueue(good);
        recovered.Stop();
        assert(recovered.Stats()["audit_write_success_total"] == 1);
    }
}
