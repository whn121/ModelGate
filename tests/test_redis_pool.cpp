#include "RedisPool.h"
#include "TrafficController.h"
#include <algorithm>
#include <cassert>
#include <cstdlib>
#include <future>
#include <iostream>
#include <thread>
using namespace modelgate;
static void CheckPartialPipeline(const ModelGateConfig::Redis &c)
{
    RedisPool pool(c);
    std::string error;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
    auto replies = pool.Pipeline({{"PING"}, {"BLPOP", c.prefix + ":empty", "1"}, {"PING"}}, error, deadline);
    assert(error == "REDIS_DEADLINE");
    assert(replies.size() == 1 && replies.front()->type == REDIS_REPLY_STATUS);
    assert(std::string(replies.front()->str) == "PONG");
    freeReplyObject(replies.front());
    // The incomplete exchange cannot leave stale replies for the next borrower.
    auto *reply = pool.Command({"ECHO", "fresh"}, error);
    assert(reply && reply->type == REDIS_REPLY_STRING && std::string(reply->str) == "fresh");
    freeReplyObject(reply);
}
static void CheckRenewalIsolation(ModelGateConfig c)
{
    c.redis.prefix += ":renew-isolation";
    TrafficController traffic(c);
    RedisPool redis(c.redis);
    std::string error;
    std::vector<std::shared_ptr<RequestContext>> contexts;
    std::vector<std::shared_ptr<Lease>> leases;
    for (const char *id : {"a", "b", "c"})
    {
        auto ctx = std::make_shared<RequestContext>();
        ctx->request_id = id;
        ctx->agent_id = "a";
        ctx->model = "m";
        std::shared_ptr<Lease> lease;
        assert(traffic.Acquire(ctx, {}, {}, 0, lease, error, {}));
        contexts.push_back(ctx);
        leases.push_back(lease);
    }
    const auto key = c.redis.prefix + ":{quota}:lease:b";
    // A command-level Lua error must not invalidate the adjacent renewals.
    auto *reply = redis.Command({"DEL", key}, error);
    assert(reply && reply->integer == 1);
    freeReplyObject(reply);
    reply = redis.Command({"HSET", key, "type", "fixture"}, error);
    assert(reply && reply->integer == 1);
    freeReplyObject(reply);
    traffic.Renew();
    std::cout << "RENEWAL_ISOLATION " << contexts[0]->cancelled << ' ' << contexts[1]->cancelled
              << ' ' << contexts[2]->cancelled << ' ' << traffic.Stats().dump() << std::endl;
    assert(!contexts[0]->cancelled && contexts[1]->cancelled && !contexts[2]->cancelled);
    assert(traffic.Stats()["lease_renew_failed_total"] == 1);
    reply = redis.Command({"DEL", key}, error);
    assert(reply && reply->integer == 1);
    freeReplyObject(reply);
    for (const auto &lease : leases)
        traffic.Release(lease);
    assert(traffic.Stats()["active_leases"] == 0);
}
int main()
{
    const char *port = std::getenv("MODELGATE_TEST_REDIS_PORT");
    if (!port)
        return 0;
    ModelGateConfig c;
    c.redis.enabled = true;
    c.redis.port = std::atoi(port);
    c.redis.pool_size = 1;
    c.redis.pool_wait_ms = 20;
    c.redis.timeout_ms = 1000;
    c.redis.prefix = "pooltest" + RandomId();
    RedisPool pool(c.redis);
    std::promise<void> enter;
    auto blocking = std::async(std::launch::async,
                               [&]
                               {
                                   std::string error;
                                   auto *r = pool.Command({"BLPOP", c.redis.prefix + ":empty", "0.2"}, error);
                                   if (r)
                                       freeReplyObject(r);
                               });
    for (int i = 0; i < 100 && pool.Stats()["redis_pool_in_use"] != 1; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    std::string error;
    auto *reply = pool.Command({"PING"}, error);
    assert(!reply && error == "REDIS_POOL_EXHAUSTED");
    blocking.get();
    reply = pool.Command({"PING"}, error);
    assert(reply);
    freeReplyObject(reply);
    assert(pool.Stats()["redis_pool_timeouts_total"] == 1);
    std::cout << "POOL_EXHAUSTION " << pool.Stats().dump() << std::endl;
    c.redis.pool_size = 4;
    c.redis.lease_ms = 1200;
    c.redis.renew_batch = 16;
    TrafficController controller(c);
    std::vector<std::shared_ptr<Lease>> leases;
    std::vector<std::shared_ptr<RequestContext>> contexts;
    for (int i = 0; i < 128; ++i)
    {
        auto ctx = std::make_shared<RequestContext>();
        ctx->agent_id = "a";
        ctx->model = "m";
        std::shared_ptr<Lease> l;
        assert(controller.Acquire(ctx, {}, {}, 0, l, error, {}));
        leases.push_back(l);
        contexts.push_back(ctx);
    }
    // Keep 128 live leases beyond three TTL periods while renewing bounded pipelines.
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(3800);
    long long max_cycle_us = 0, max_clock_step_ms = 0;
    auto wall_before = UnixMillis();
    bool reported_loss = false;
    auto previous = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() < until)
    {
        const auto now = std::chrono::steady_clock::now();
        max_cycle_us = std::max<long long>(
            max_cycle_us, std::chrono::duration_cast<std::chrono::microseconds>(now - previous).count());
        const auto wall_now = UnixMillis();
        const auto steady_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - previous).count();
        max_clock_step_ms = std::max<long long>(max_clock_step_ms, std::llabs(wall_now - wall_before - steady_ms));
        wall_before = wall_now;
        previous = now;
        controller.Renew();
        const auto lost = std::find_if(contexts.begin(), contexts.end(),
                                       [](const auto &ctx) { return ctx->cancelled.load(); });
        if (!reported_loss && lost != contexts.end())
        {
            reported_loss = true;
            const auto &lease = leases[lost - contexts.begin()];
            RedisPool inspect(c.redis);
            std::vector<std::vector<std::string>> diagnostic = {
                {"TIME"}, {"PTTL", c.redis.prefix + ":{quota}:lease:" + lease->id}};
            for (const auto &scope : lease->scopes)
                diagnostic.push_back({"ZSCORE", scope + ":leases", lease->id});
            std::cout << "FIRST_LEASE_LOSS wall_ms=" << UnixMillis() << " steady_remaining_ms="
                      << std::chrono::duration_cast<std::chrono::milliseconds>(lease->valid_until - std::chrono::steady_clock::now()).count()
                      << " max_clock_step_ms=" << max_clock_step_ms;
            for (const auto &command : diagnostic)
            {
                auto *response = inspect.Command(command, error);
                if (response)
                {
                    std::cout << " " << command[0] << " type=" << response->type << " int=" << response->integer;
                    if (response->str) std::cout << " value=" << response->str;
                    if (response->type == REDIS_REPLY_ARRAY)
                        for (std::size_t j = 0; j < response->elements; ++j)
                            if (response->element[j]->str) std::cout << " value=" << response->element[j]->str;
                    freeReplyObject(response);
                }
            }
            std::cout << std::endl;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    std::cout << "RENEWAL_DIAGNOSTIC max_cycle_us=" << max_cycle_us << " max_clock_step_ms=" << max_clock_step_ms << " stats=" << controller.Stats().dump()
              << std::endl;
    assert(controller.Stats()["active_leases"] == 128);
    for (const auto &ctx : contexts)
        assert(!ctx->cancelled);
    std::cout << "LEASE_RENEWAL " << controller.Stats().dump() << std::endl;
    std::atomic<bool> stop{false};
    std::thread renew(
        [&]
        {
            while (!stop)
            {
                controller.Renew();
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        });
    std::vector<std::thread> workers;
    for (int w = 0; w < 8; ++w)
        workers.emplace_back(
            [&, w]
            {
                for (int i = w; i < 128; i += 8)
                {
                    controller.Release(leases[i]);
                    controller.Release(leases[i]);
                }
            });
    for (auto &worker : workers)
        worker.join();
    stop = true;
    renew.join();
    controller.Renew();
    assert(controller.Stats()["active_leases"] == 0);
    for (const auto &ctx : contexts)
        assert(!ctx->cancelled);
    std::cout << "RENEW_RELEASE_RACE " << controller.Stats().dump() << std::endl;
    // Every per-request lease has gone; no post-release renewal resurrected it.
    RedisPool verify(c.redis);
    for (const auto &l : leases)
    {
        auto *r = verify.Command({"EXISTS", c.redis.prefix + ":{quota}:lease:" + l->id}, error);
        assert(r && r->integer == 0);
        freeReplyObject(r);
    }
    c.redis.pool_size = 1;
    CheckPartialPipeline(c.redis);
    CheckRenewalIsolation(c);
}
