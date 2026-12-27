#include "TrafficController.h"
#include <cassert>
#include <cstdlib>
#include <future>
#include <iostream>
#include <thread>
using namespace modelgate;

// Test-only loss at the hiredis/pool boundary. The real Redis instance executed
// the script, but the caller receives no reply. Never intercept SELECT or retries.
static thread_local bool drop_acquire_reply;
extern "C" int __real_redisGetReplyFromReader(redisContext *, void **);
extern "C" int __wrap_redisGetReplyFromReader(redisContext *context, void **reply)
{
    const int rc = __real_redisGetReplyFromReader(context, reply);
    if (drop_acquire_reply && rc == REDIS_OK && *reply)
    {
        auto *r = static_cast<redisReply *>(*reply);
        if (r->type == REDIS_REPLY_ARRAY && r->elements == 2 && r->element[0]->str &&
            std::string(r->element[0]->str) == "OK")
        {
            drop_acquire_reply = false;
            freeReplyObject(r);
            *reply = nullptr;
            return REDIS_ERR;
        }
    }
    return rc;
}
int main()
{
    const char *port = std::getenv("MODELGATE_TEST_REDIS_PORT");
    assert(port); // Invoked by the real Redis fixture; missing service is never a silent PASS.
    ModelGateConfig cfg;
    cfg.redis.enabled = true;
    cfg.redis.port = std::atoi(port);
    cfg.redis.prefix = "final" + RandomId();
    cfg.redis.lease_ms = 1000;
    TrafficController traffic(cfg);
    RedisPool redis(cfg.redis);
    auto ctx = []
    {
        auto c = std::make_shared<RequestContext>();
        c->agent_id = "a";
        c->model = "m";
        return c;
    };
    auto command = [&](std::vector<std::string> args)
    {
        std::string e;
        auto *r = redis.Command(args, e);
        assert(r && e.empty());
        return r;
    };
    std::string error;
    std::shared_ptr<Lease> a, b;
    {
        auto loss_cfg = cfg;
        loss_cfg.redis.prefix += "-loss";
        TrafficController first(loss_cfg), second(loss_cfg);
        const Limits last_slot{0, 0, 1};
        const auto lost = ctx(), old = ctx(), current = ctx();
        drop_acquire_reply = true;
        assert(!first.Acquire(lost, {}, {}, 0, a, error, last_slot));
        assert(!drop_acquire_reply && !a && error == "REDIS_UNAVAILABLE");
        assert(first.Stats()["active_leases"] == 0);
        auto *reply = command({"GET", loss_cfg.redis.prefix + ":{quota}:lease:" + lost->request_id});
        assert(reply->str && reply->str == lost->request_id);
        freeReplyObject(reply);
        assert(!second.Acquire(lost, {}, {}, 0, b, error, last_slot) && error == "DUPLICATE_LEASE");
        assert(!second.Acquire(ctx(), {}, {}, 0, b, error, last_slot) && error == "CONCURRENCY_LIMIT");
        std::this_thread::sleep_for(std::chrono::milliseconds(1100));
        assert(first.Acquire(old, {}, {}, 0, a, error, last_slot));
        std::this_thread::sleep_for(std::chrono::milliseconds(1100));
        assert(second.Acquire(current, {}, {}, 0, b, error, last_slot));
        first.Release(a);
        first.Release(a);
        assert(first.Stats()["lease_release_missing_total"] == 1);
        assert(!first.Acquire(ctx(), {}, {}, 0, a, error, last_slot) && error == "CONCURRENCY_LIMIT");
        reply = command({"ZRANGE", b->scopes.front() + ":leases", "0", "-1"});
        assert(reply->elements == 1 && reply->element[0]->str == current->request_id);
        freeReplyObject(reply);
        second.Release(b);
        std::cout << "Lost grant, expired owner, replacement: " << lost->request_id << ' ' << old->request_id
                  << ' ' << current->request_id << std::endl;
    }
    // Independent controllers share the same batch and global buckets in Redis.
    auto isolated = cfg;
    isolated.redis.prefix += "-batch";
    isolated.batch_concurrency = 2;
    isolated.batch_tpm_limit = 30;
    TrafficController ingress(isolated), replica(isolated);
    const Limits global{0, 60, 8};
    auto batch = ctx();
    batch->batch = true;
    assert(!ingress.Acquire(batch, {}, {}, 60, a, error, global));
    assert(error == "BATCH_TPM_LIMIT");
    assert(ingress.Acquire(batch, {}, {}, 30, a, error, global));
    auto other = ctx();
    other->agent_id = "another-tenant";
    other->batch = true;
    assert(!replica.Acquire(other, {}, {}, 10, b, error, global));
    assert(error == "BATCH_TPM_LIMIT");
    assert(replica.Acquire(ctx(), {}, {}, 30, b, error, global));
    replica.Release(b, -1); // Unknown usage retains the entire reservation.
    ingress.Release(a, 0);  // A known refund reaches both buckets via the same release.
    assert(replica.Acquire(other, {}, {}, 30, b, error, global));
    replica.Release(b, -1);
    auto next_batch = ctx();
    next_batch->batch = true;
    assert(!ingress.Acquire(next_batch, {}, {}, 10, a, error, global));
    assert(error == "TPM_LIMIT");

    auto first = ctx();
    assert(traffic.Acquire(first, {}, {}, 0, a, error, {}));
    assert(!traffic.Acquire(first, {}, {}, 0, b, error, {}));
    assert(error == "DUPLICATE_LEASE");
    traffic.Release(a);
    assert(!traffic.Acquire(first, {}, {}, 0, b, error, {}));
    assert(error == "DUPLICATE_LEASE");

    assert(!traffic.Acquire(ctx(), {}, {0, 1, 0}, 2, a, error, {1, 0, 0}));
    assert(traffic.Acquire(ctx(), {}, {}, 0, a, error, {1, 0, 0}));
    traffic.Release(a);
    assert(!traffic.Acquire(ctx(), {}, {}, 0, a, error, {1, 0, 0}));
    assert(error == "RPM_LIMIT");

    assert(traffic.Acquire(ctx(), {0, 100, 1}, {}, 100, a, error, {}));
    traffic.Release(a, 20);
    traffic.Release(a, 0);
    assert(!traffic.Acquire(ctx(), {0, 100, 1}, {}, 81, b, error, {}));
    assert(traffic.Acquire(ctx(), {0, 100, 1}, {}, 80, b, error, {}));
    traffic.Release(b, 180);
    auto *r = command({"HGET", a->scopes[1] + ":bucket", "t"});
    assert(r->type == REDIS_REPLY_STRING && std::stoll(r->str) < 0);
    freeReplyObject(r);
    r = command({"PTTL", a->scopes[1] + ":bucket"});
    assert(r->integer > 60000);
    freeReplyObject(r);
    assert(!traffic.Acquire(ctx(), {0, 100, 1}, {}, 1, b, error, {}));
    // Remove only this test's bucket after completing every lease, to isolate the next case.
    r = command({"DEL", a->scopes[1] + ":bucket"});
    freeReplyObject(r);
    assert(traffic.Acquire(ctx(), {0, 100, 1}, {}, 100, b, error, {}));
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    traffic.Release(b, 0);
    assert(!traffic.Acquire(ctx(), {0, 100, 1}, {}, 100, b, error, {}));
    assert(error == "TPM_LIMIT");

    // A future last-refill timestamp models server TIME moving backward. Its TTL
    // must also retain the frozen interval, not silently recreate a full bucket.
    auto clock_context = ctx();
    clock_context->agent_id = "clock-rollback";
    assert(traffic.Acquire(clock_context, {0, 100, 0}, {}, 100, b, error, {}));
    r = command({"TIME"});
    const auto now = std::stoll(r->element[0]->str) * 1000 + std::stoll(r->element[1]->str) / 1000;
    freeReplyObject(r);
    r = command({"HSET", b->scopes[1] + ":bucket", "at", std::to_string(now + 3600000)});
    freeReplyObject(r);
    traffic.Release(b, 100);
    r = command({"PTTL", b->scopes[1] + ":bucket"});
    assert(r->integer > 3600000);
    freeReplyObject(r);

    // Wrong Redis key type must reject before changing the global bucket/leases.
    r = command({"SET", a->scopes[2] + ":bucket", "wrong-type"});
    freeReplyObject(r);
    r = command({"HGETALL", a->scopes[0] + ":bucket"});
    std::vector<std::string> before;
    for (size_t i = 0; i < r->elements; ++i)
        before.emplace_back(r->element[i]->str);
    freeReplyObject(r);
    assert(!traffic.Acquire(ctx(), {}, {}, 0, b, error, {}));
    assert(error == "QUOTA_STATE_ERROR");
    r = command({"HGETALL", a->scopes[0] + ":bucket"});
    std::vector<std::string> after;
    for (size_t i = 0; i < r->elements; ++i)
        after.emplace_back(r->element[i]->str);
    freeReplyObject(r);
    assert(before == after);

    // Pool wait must honor a shorter request deadline and recover afterward.
    cfg.redis.pool_size = 1;
    cfg.redis.pool_wait_ms = 1000;
    cfg.redis.timeout_ms = 1000;
    RedisPool pool(cfg.redis);
    auto blocker = std::async(std::launch::async,
                              [&]
                              {
                                  std::string e;
                                  auto *reply =
                                      pool.Command({"BLPOP", cfg.redis.prefix + ":empty", "0.3"}, e);
                                  assert(reply);
                                  freeReplyObject(reply);
                              });
    for (int i = 0; i < 100 && pool.Stats()["redis_pool_in_use"] != 1; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    auto start = std::chrono::steady_clock::now();
    r = pool.Command({"PING"}, error, start + std::chrono::milliseconds(30));
    assert(!r && error == "REDIS_DEADLINE");
    assert(std::chrono::steady_clock::now() - start < std::chrono::milliseconds(150));
    blocker.get();
    r = pool.Command({"PING"}, error);
    assert(r);
    freeReplyObject(r);
    std::cout << "REAL Redis atomic rejection/duplicate/refund/debt TTL/expired refund/key type/deadline "
                 "recovery: PASS\n";
}
