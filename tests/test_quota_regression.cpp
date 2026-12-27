#include "TrafficController.h"
#include "UpstreamRegistry.h"
#include <atomic>
#include <cassert>
#include <future>
#include <iostream>
#include <thread>
using namespace modelgate;
namespace
{
std::atomic<long long> wall{1800000000000LL + 59900};
auto Context()
{
    auto ctx = std::make_shared<RequestContext>();
    ctx->agent_id = "agent";
    ctx->model = "model";
    return ctx;
}
} // namespace
extern "C" long long __wrap__ZN9modelgate10UnixMillisEv()
{
    return wall.load();
}
int main()
{
    ModelGateConfig cfg;
    TrafficController traffic(cfg);
    std::string error;
    std::shared_ptr<Lease> lease, other;
    auto ctx = Context();
    assert(traffic.Acquire(ctx, {100, 0, 0}, {}, 0, lease, error, {}));
    assert(!traffic.Acquire(ctx, {}, {}, 0, other, error, {}));
    assert(error == "DUPLICATE_LEASE");
    traffic.Release(lease);
    assert(!traffic.Acquire(ctx, {}, {}, 0, other, error, {}));
    wall += 200; // Cross a natural minute, but only 1/3 of an RPM token has refilled.
    assert(!traffic.Acquire(Context(), {100, 0, 0}, {}, 0, other, error, {}));
    assert(error == "RPM_LIMIT");
    wall += 400;
    assert(traffic.Acquire(Context(), {100, 0, 0}, {}, 0, other, error, {}));
    traffic.Release(other);
    wall -= 10000; // Rollback must not mint credit.
    assert(!traffic.Acquire(Context(), {100, 0, 0}, {}, 0, other, error, {}));
    wall += 10000;

    TrafficController tokens(cfg);
    assert(tokens.Acquire(Context(), {0, 100, 0}, {}, 100, lease, error, {}));
    tokens.Release(lease, 20); // Refund 80, not RPM.
    tokens.Release(lease, 0);  // No double refund.
    assert(!tokens.Acquire(Context(), {0, 100, 0}, {}, 81, other, error, {}));
    assert(tokens.Acquire(Context(), {0, 100, 0}, {}, 80, other, error, {}));
    tokens.Release(other, 180); // 100 tokens of debt.
    wall += 60000;
    assert(!tokens.Acquire(Context(), {0, 100, 0}, {}, 1, other, error, {}));
    wall += 600;
    assert(tokens.Acquire(Context(), {0, 100, 0}, {}, 1, other, error, {}));
    tokens.Release(other);

    TrafficController expiry(cfg);
    assert(expiry.Acquire(Context(), {0, 100, 1}, {}, 100, lease, error, {}));
    wall += cfg.redis.lease_ms + 1;
    expiry.Release(lease, 0); // Expired lease must retain its reservation.
    assert(!expiry.Acquire(Context(), {0, 100, 1}, {}, 100, other, error, {}));
    assert(error == "TPM_LIMIT");

    TrafficController atomic(cfg);
    bool no_debit = false;
    auto keyed = Context();
    assert(!atomic.Acquire(keyed, {}, {0, 1, 0}, 2, lease, error, {1, 0, 0}, &no_debit));
    assert(no_debit && error == "TPM_LIMIT");
    assert(atomic.Acquire(keyed, {}, {}, 0, lease, error, {1, 0, 0}, &no_debit));
    assert(!no_debit);
    assert(!atomic.Acquire(keyed, {}, {}, 0, other, error, {}, &no_debit));
    assert(!no_debit && error == "DUPLICATE_LEASE");
    assert(atomic.Release(lease, 0));

    TrafficController concurrent(cfg);
    auto shared = Context();
    std::atomic<int> accepted{0};
    std::vector<std::future<void>> threads;
    for (int i = 0; i < 32; ++i)
        threads.push_back(std::async(std::launch::async,
                                     [&]
                                     {
                                         std::shared_ptr<Lease> l;
                                         std::string e;
                                         if (concurrent.Acquire(shared, {}, {}, 0, l, e, {}))
                                         {
                                             ++accepted;
                                             concurrent.Release(l);
                                         }
                                     }));
    for (auto &f : threads)
        f.get();
    assert(accepted == 1 && concurrent.Stats()["active_leases"] == 0);

    UpstreamConfig up{"one", "m", "http://127.0.0.1:1/v1", "", 1000, true};
    UpstreamRegistry router({up}, 1, 200, 1);
    router.Report("one", true);
    std::this_thread::sleep_for(std::chrono::milliseconds(210));
    auto probe = router.Pick("m");
    assert(probe);
    router.Report("one", false, probe->circuit_epoch, true);
    assert(router.Status()[0]["circuit"] == "HALF_OPEN");
    assert(router.Status()[0]["half_open_active"] == 0);
    probe = router.Pick("m");
    assert(probe);
    router.Report("one", true, probe->circuit_epoch);
    router.Report("one", false, probe->circuit_epoch); // Stale success cannot close OPEN.
    assert(router.Status()[0]["circuit"] == "OPEN");
    std::this_thread::sleep_for(std::chrono::milliseconds(210));
    probe = router.Pick("m");
    assert(probe);
    router.Report("one", false, probe->circuit_epoch);
    assert(router.Status()[0]["circuit"] == "CLOSED");
    std::cout << "integer refill/minute boundary/clock rollback/refund/debt/expiry/32-way duplicate/neutral "
                 "probe: PASS\n";
}
