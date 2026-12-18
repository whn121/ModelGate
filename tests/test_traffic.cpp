#include "TrafficController.h"
#include "UpstreamRegistry.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <thread>
using namespace modelgate;
int main()
{
    ModelGateConfig cfg;
    cfg.redis.prefix = "invariants" + RandomId();
    cfg.redis.lease_ms = 1000;
    if (const char *p = std::getenv("MODELGATE_TEST_REDIS_PORT"))
    {
        cfg.redis.enabled = true;
        cfg.redis.port = std::atoi(p);
    }
    TrafficController t(cfg);
    auto ctx = []()
    {
        auto c = std::make_shared<RequestContext>();
        c->agent_id = "a";
        c->model = "m";
        return c;
    };
    std::shared_ptr<Lease> a, b;
    std::string error;
    assert(!t.Acquire(ctx(), {1, 1, 1}, {}, 2, a, error, {}));
    assert(error == "TPM_LIMIT");
    assert(t.Acquire(ctx(), {1, 1, 1}, {}, 1, a, error, {}));
    assert(!t.Acquire(ctx(), {1, 1, 1}, {}, 1, b, error, {}));
    assert(error == "RPM_LIMIT");
    t.Release(a, 0);
    t.Release(a, 0);
    assert(t.Stats()["active_leases"] == 0);
    // RPM is charged once and never refunded; TPM settlement cannot double refund.
    assert(!t.Acquire(ctx(), {1, 1, 1}, {}, 1, b, error, {}));
    auto second = ctx();
    second->agent_id = "b";
    assert(t.Acquire(second, {0, 0, 1}, {}, 0, b, error, {}));
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    auto third = ctx();
    third->agent_id = "b";
    std::shared_ptr<Lease> newer;
    assert(t.Acquire(third, {0, 0, 1}, {}, 0, newer, error, {}));
    t.Release(b); // An old expired ID must not release a newer request's lease.
    auto fourth = ctx();
    fourth->agent_id = "b";
    assert(!t.Acquire(fourth, {0, 0, 1}, {}, 0, b, error, {}));
    assert(error == "CONCURRENCY_LIMIT");
    t.Release(newer);
    assert(t.Acquire(fourth, {0, 0, 1}, {}, 0, b, error, {}));
    t.Renew();
    assert(!fourth->cancelled);
    t.Release(b);
    auto c = ctx();
    assert(c->Finish());
    assert(!c->Finish());
    // Circuit breakers must survive healthy probes; half-open admission is bounded.
    UpstreamConfig u{"one", "m", "http://127.0.0.1:1/v1", "", 1000, true};
    UpstreamRegistry registry({u}, 1, 200, 1);
    assert(registry.Pick("m"));
    registry.Report("one", true);
    registry.MarkHealthy("one", true);
    assert(!registry.Pick("m"));
    std::this_thread::sleep_for(std::chrono::milliseconds(210));
    auto probe = registry.Pick("m");
    assert(probe);
    assert(!registry.Pick("m"));
    registry.Report("one", false, probe->circuit_epoch);
    assert(registry.Pick("m"));
    std::printf("Evidence: lease renewed and released (%s); healthy flag cannot bypass open circuit; "
                "one half-open probe admitted, success restores routing\n", cfg.redis.enabled ? "Redis" : "local");
    return 0;
}
