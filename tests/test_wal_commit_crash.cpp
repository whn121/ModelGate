#include "Persistence.h"
#include "RequestContext.h"
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
using namespace modelgate;
static bool crash_checkpoint = false;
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
    crash_checkpoint = std::string(argv[4]) == "crash";
    Persistence persistence(c);
    if (crash_checkpoint)
    {
        auto now = UnixMillis();
        persistence.Enqueue(
            {{"request_id", argv[3]},
             {"request_time", now},
             {"agent_id", "crash-window"},
             {"model", "m"},
             {"http_status", 200},
             {"state", "COMPLETED"},
             {"usage", {{"prompt_tokens", 4}, {"completion_tokens", 3}, {"total_tokens", 7}}}});
    }
    else
        for (int i = 0; i < 500 && persistence.Stats()["wal_pending_records"].get<int>() > 0; ++i)
            ::usleep(10000);
    persistence.Stop();
    assert(!crash_checkpoint);
    assert(persistence.Stats()["wal_pending_records"] == 0);
}
