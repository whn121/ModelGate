#include "DispatchQueue.h"
#include "UpstreamRegistry.h"
#include <cassert>
#include <future>
#include <iostream>

using namespace modelgate;
using namespace std::chrono;

static void Reservations()
{
    ModelGateConfig::Routing options;
    options.pressure = options.require_kv = true;
    UpstreamRegistry router({{"a", "m", "", ""}, {"b", "m", "", ""}}, 1, 100, 1, 5000, options);
    auto now = steady_clock::now();
    router.UpdateLoad("a", {0, 0, 1, .8, now, .1}, 0);
    router.UpdateLoad("b", {0, 0, 1, .1, now, .8}, 0);
    auto first = router.Pick("m");
    assert(first && first->name == "a"); // KV wins over the inverted proxy.
    auto second = router.Pick("m");
    assert(second && second->name == "b");
    router.Report("b", false, second->circuit_epoch, true);
    router.Report("b", false, second->circuit_epoch, true);
    router.UpdateLoad("a", {0, 0, 1, .8, steady_clock::now(), .1}, 0);
    auto third = router.Pick("m");
    assert(third && third->name == "b"); // Scrape has not yet seen the live request on A.
    router.Report("b", false, third->circuit_epoch);
    router.Report("a", false, first->circuit_epoch);
    assert(router.RoutingMetrics().find("live_reservations 0\n") != std::string::npos);
    auto fourth = router.Pick("m");
    assert(fourth && fourth->name == "a");
    router.MarkHealthy("a", false);
    router.MarkHealthy("a", true);
    router.UpdateLoad("a", {0, 0, 1, 0, steady_clock::now(), 0}, 0);
    router.Report("a", true, fourth->circuit_epoch);
    auto fallback = router.Pick("m");
    assert(fallback && router.HealthyCount() == 2);
    router.Report(fallback->name, false, fallback->circuit_epoch);
    router.UpdateLoad("a", {0, 0, 1, 0, steady_clock::now()}, router.LoadEpoch("a"));
    auto missing = router.Pick("m");
    router.Report(missing->name, false, missing->circuit_epoch);
    assert(router.RoutingMetrics().find("weighted_fallback_picks_total 2\n") != std::string::npos);
    std::cout << router.RoutingMetrics();
}

static void StalePressureFallsBack()
{
    ModelGateConfig::Routing options;
    options.pressure = options.require_kv = true;
    UpstreamRegistry router({{"a", "m", "", ""}, {"b", "m", "", ""}}, 1, 100, 1, 5000, options);
    const auto now = steady_clock::now();
    router.UpdateLoad("a", {2, 0, 1, .8, now, .8}, 0);
    router.UpdateLoad("b", {0, 0, 1, 0, now - seconds(6), 0}, 0);
    auto first = router.Pick("m");
    assert(first && first->name == "a"); // Ignore the apparently idle but stale B.
    router.Report(first->name, false, first->circuit_epoch);
    router.UpdateLoad("b", {0, 0, 1, 0, now, 0}, 0);
    auto second = router.Pick("m");
    assert(second && second->name == "b");
    router.Report(second->name, false, second->circuit_epoch);
    const auto metrics = router.RoutingMetrics();
    assert(metrics.find("weighted_fallback_picks_total 1\n") != std::string::npos);
    assert(metrics.find("least_load_picks_total 1\n") != std::string::npos);
    assert(metrics.find("live_reservations 0\n") != std::string::npos);
}

static void Schedule(bool aged)
{
    DispatchQueue queue({1, 4, 50, aged ? 10 : 5000, true});
    std::promise<void> started, resume, done;
    std::vector<std::string> order;
    auto submit = [&](std::string name, std::string tenant, int weight, int estimate, int actual, int ms = 3000)
    {
        auto ctx = std::make_shared<RequestContext>();
        ctx->deadline = steady_clock::now() + milliseconds(ms);
        ctx->agent_id = tenant;
        ctx->client_alive = [] { return true; };
        ctx->estimate = estimate;
        ctx->token_weight = weight;
        return queue.Submit({ctx, ctx->deadline, [&, ctx, name, actual]
        {
            if (name == "hold")
            {
                started.set_value();
                resume.get_future().wait();
            }
            order.push_back(name);
            queue.Settle(*ctx, actual);
            if (order.size() == 5)
                done.set_value();
        }, [] { assert(false); }});
    };
    assert(!submit("hold", "other", 1, 1, 1));
    started.get_future().wait();
    assert(std::string(submit("late", "A", 1, 9, 9, 70)) == "SLO_OVERLOAD");
    assert(!submit("long", "A", 1, 100, 20));
    assert(!submit("short", "A", 1, 3, 3));
    assert(!submit("weighted", "B", 4, 8, 40));
    assert(!submit("second", "B", 4, 9, -1));
    assert(std::string(submit("full", "B", 4, 9, 9)) == "DISPATCH_FULL");
    if (aged)
        std::this_thread::sleep_for(milliseconds(30));
    resume.set_value();
    done.get_future().wait();
    queue.Stop();
    auto expected = aged ? std::vector<std::string>{"hold", "long", "short", "weighted", "second"}
                         : std::vector<std::string>{"hold", "weighted", "short", "second", "long"};
    for (const auto &name : order)
        std::cout << name << ' ';
    std::cout << '\n' << queue.Metrics();
    assert(expected == order);
    assert(queue.Metrics().find("corrected_total 2\n") != std::string::npos);
}
int main()
{
    Reservations();
    StalePressureFallsBack();
    Schedule(true);
    Schedule(false);
}
