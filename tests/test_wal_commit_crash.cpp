#include "Persistence.h"
#include "RequestContext.h"
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
using namespace modelgate;
static bool crash_checkpoint = false;
static bool lose_commit_ack = false;
static bool commit_ack_lost = false;
// Freeze one empty Read after it releases the WAL mutex, while the spooler finishes.
static bool stop_after_empty = false;
static std::mutex empty_mutex;
static std::condition_variable empty_cv;
static bool empty_read = false, release_read = false;
using WalRecords = std::vector<AuditWal::Record>;
extern "C" WalRecords __real__ZN9modelgate8AuditWal4ReadEm(AuditWal *, std::size_t);
extern "C" WalRecords __wrap__ZN9modelgate8AuditWal4ReadEm(AuditWal *wal, std::size_t limit)
{
    auto records = __real__ZN9modelgate8AuditWal4ReadEm(wal, limit);
    if (stop_after_empty && records.empty())
    {
        std::unique_lock<std::mutex> g(empty_mutex);
        if (!empty_read)
        {
            empty_read = true;
            empty_cv.notify_one();
            assert(empty_cv.wait_for(g, std::chrono::seconds(3), [] { return release_read; }));
        }
    }
    return records;
}
extern "C" int __real_mysql_query(MYSQL *, const char *);
extern "C" int __wrap_mysql_query(MYSQL *db, const char *query)
{
    const auto result = __real_mysql_query(db, query);
    if (lose_commit_ack && !commit_ack_lost && result == 0 && std::strcmp(query, "COMMIT") == 0)
    {
        // The server committed; simulate a failed client return at the call boundary.
        commit_ack_lost = true;
        return 1;
    }
    return result;
}
extern "C" int __real_rename(const char *, const char *);
extern "C" int __wrap_rename(const char *source, const char *target)
{
    // Deterministic syscall boundary after the real database COMMIT and checkpoint fdatasync.
    if (crash_checkpoint && std::strstr(target, "/checkpoint"))
        ::_exit(88);
    return __real_rename(source, target);
}
int main(int argc, char **argv)
{
    assert(argc == 5);
    ModelGateConfig c;
    c.mysql.enabled = true;
    c.mysql.host = "localhost";
    c.mysql.user = "root";
    c.mysql.socket = argv[1];
    c.mysql.timeout_seconds = 1;
    c.wal.enabled = true;
    c.wal.directory = argv[2];
    c.wal.sync_ms = 0;
    c.audit_shutdown_ms = 5000;
    const std::string mode = argv[4];
    const bool ledger = mode.rfind("ledger-", 0) == 0;
    stop_after_empty = mode == "shutdown-drain";
    const bool enqueue = mode == "crash" || mode == "ledger-crash" || mode == "ledger-ack-lost" || stop_after_empty;
    crash_checkpoint = mode == "crash" || mode == "ledger-crash" || mode == "ledger-replay-crash";
    lose_commit_ack = mode == "ledger-ack-lost";
    c.usage_ledger = ledger;
    Persistence persistence(c);
    if (stop_after_empty)
    {
        std::unique_lock<std::mutex> g(empty_mutex);
        assert(empty_cv.wait_for(g, std::chrono::seconds(3), [] { return empty_read; }));
    }
    if (enqueue)
    {
        auto now = UnixMillis();
        nlohmann::json row = {{"request_id", argv[3]},
             {"request_time", now},
             {"agent_id", "crash-window"},
             {"model", "m"},
             {"http_status", 200},
             {"state", "COMPLETED"},
             {"usage", {{"prompt_tokens", 4}, {"completion_tokens", 3}, {"total_tokens", 7}}}};
        if (ledger)
        {
            RequestContext ctx;
            ctx.request_id = argv[3];
            ctx.agent_id = "crash-window";
            ctx.model = "m";
            ctx.client_alive = [] { return true; };
            assert(persistence.BeginUsageAttempt(ctx, "replay-fixture", 1, 10));
            row["finish_time"] = now;
            row["metered_attempts"] = nlohmann::json::array({
                {{"number", 1}, {"status", 200}, {"state", "confirmed"}, {"usage", row.at("usage")}}});
        }
        persistence.Enqueue(std::move(row));
    }
    else
        for (int i = 0; i < 500 && persistence.Stats()["wal_pending_records"].get<int>() > 0; ++i)
            ::usleep(10000);
    if (stop_after_empty)
    {
        std::thread shutdown([&] { persistence.Stop(); });
        const auto timeout = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!persistence.Stats().at("audit_spool_done").get<bool>() && std::chrono::steady_clock::now() < timeout)
            ::usleep(5000);
        const auto ready = persistence.Stats();
        assert(ready["audit_spool_done"] == true && ready["wal_pending_records"] == 1);
        {
            std::lock_guard<std::mutex> g(empty_mutex);
            release_read = true;
        }
        empty_cv.notify_one();
        shutdown.join();
        assert(persistence.Stats()["audit_write_success_total"] == 1);
    }
    else
        persistence.Stop();
    assert(!crash_checkpoint);
    if (lose_commit_ack)
        assert(commit_ack_lost && persistence.Stats()["audit_write_failed_total"].get<int>() >= 1);
    assert(persistence.Stats()["wal_pending_records"] == 0);
}
