#include "RedisPool.h"
#include "TrafficController.h"
#include <cassert>
#include <cstdlib>
#include <future>
#include <iostream>
#include <thread>
using namespace modelgate;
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
    while (std::chrono::steady_clock::now() < until)
    {
        controller.Renew();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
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
}
