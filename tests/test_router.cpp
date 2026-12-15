#include "ModelGateService.h"
#include "HttpRequest.h"

#include <cassert>
#include <iostream>
#include <string>
#include <thread>

static void CheckInterleavedModels()
{
    modelgate::UpstreamRegistry router({{"a1", "a", "", ""}, {"a2", "a", "", ""},
                                       {"b1", "b", "", ""}, {"b2", "b", "", ""}});
    for (int i = 0; i < 4; ++i)
    {
        const auto a = router.Pick("a");
        const auto b = router.Pick("b");
        assert(a && a->name == (i % 2 ? "a2" : "a1"));
        assert(b && b->name == (i % 2 ? "b2" : "b1"));
    }
    // Health and retry exclusions still apply before the model's cursor is used.
    router.MarkHealthy("a1", false);
    const auto a = router.Pick("a");
    assert(a && a->name == "a2");
    assert(!router.Pick("a", {"a2"}));
    assert(!router.Pick("missing"));
    const auto b = router.Pick("b");
    assert(b && b->name == "b1");
}

static void CheckWeightedRouting()
{
    modelgate::UpstreamConfig stable{"stable", "public", "", ""}, canary{"canary", "public", "", ""};
    stable.weight = 4;
    canary.served_model = "model-v2";
    modelgate::UpstreamRegistry router({stable, canary}, 1);
    int canaries = 0;
    for (int i = 0; i < 50; ++i)
    {
        const auto pick = router.Pick("public");
        assert(pick);
        if (pick->name == "canary")
        {
            assert(pick->served_model == "model-v2");
            ++canaries;
        }
        const auto failover = router.Pick("public", {"stable"});
        assert(failover && failover->name == "canary");
    }
    assert(canaries == 10);
    router.Report("canary", true);
    assert(!router.Pick("public", {"stable"}));
    assert(router.Pick("public")->name == "stable");
}

static void CheckLlamaRouting()
{
    using namespace std::chrono;
    using modelgate::LlamaLoadSample;
    modelgate::UpstreamRegistry router({{"a", "m", "", ""}, {"b", "m", "", ""}}, 1, 1000, 1, 5000);
    const auto now = steady_clock::now();
    assert(router.Pick("m")->name == "a");
    router.UpdateLoad("a", LlamaLoadSample{0, 1, 1, 0.6, now}, router.LoadEpoch("a"));
    router.UpdateLoad("b", LlamaLoadSample{0, 1, 1, 0.1, now - seconds(6)}, router.LoadEpoch("b"));
    assert(router.Pick("m")->name == "b"); // Stale peer makes the whole set fall back.
    router.UpdateLoad("b", LlamaLoadSample{0, 1, 1, 0.1, now}, router.LoadEpoch("b"));
    assert(router.Pick("m")->name == "b"); // Active context breaks the processing tie.
    assert(router.Pick("m")->name == "a"); // A dispatch since the scrape raises the next score.
    router.UpdateLoad("a", LlamaLoadSample{2, 1, 1, 0.0, now + microseconds(1)}, router.LoadEpoch("a"));
    router.UpdateLoad("b", LlamaLoadSample{0, 1, 1, 0.7, now + microseconds(1)}, router.LoadEpoch("b"));
    assert(router.Pick("m")->name == "b"); // Deferred requests outweigh context pressure here.
    assert(router.Pick("m", {"b"})->name == "a");
    router.Report("b", true);
    assert(router.Pick("m")->name == "a");
    assert(router.RoutingMetrics().find("weighted_fallback_picks_total 2") != std::string::npos);
}

static bool CheckLlamaLoadEpoch()
{
    using namespace std::chrono;
    modelgate::UpstreamRegistry router({{"a", "m", "", ""}, {"b", "m", "", ""}}, 1, 100, 1, 5000);
    const auto now = steady_clock::now();
    router.MarkHealthy("a", false);
    const auto during_fault = router.LoadEpoch("a");
    router.MarkHealthy("a", true);
    router.UpdateLoad("a", {0, 0, 1, 0, now}, during_fault);
    router.UpdateLoad("b", {9, 0, 1, 0, now}, router.LoadEpoch("b"));
    router.Pick("m");
    const auto fallback = router.RoutingMetrics().find("weighted_fallback_picks_total 1") != std::string::npos;
    router.UpdateLoad("a", {0, 0, 1, 0, steady_clock::now()}, router.LoadEpoch("a"));
    const auto recovered = router.Pick("m");
    const auto fresh = recovered && recovered->name == "a" &&
                       router.RoutingMetrics().find("least_load_picks_total 1") != std::string::npos;
    std::cout << "sampling during failure, returns after recovery: fallback=" << fallback
              << " fresh sample restores least-load=" << fresh << std::endl;
    return fallback && fresh;
}

static bool CheckLlamaRecoveryProbe()
{
    using namespace std::chrono;
    modelgate::UpstreamConfig a{"a", "m", "", ""}, b{"b", "m", "", ""};
    b.weight = 10;
    modelgate::UpstreamRegistry router({a, b}, 1, 30, 2, 5000);
    router.Report("a", true);
    const auto backoff = !router.Pick("m", {"b"});
    std::this_thread::sleep_for(milliseconds(40));
    const auto sample = [&] {
        const auto now = steady_clock::now();
        router.UpdateLoad("a", {50, 0, 1, 0, now}, router.LoadEpoch("a"));
        router.UpdateLoad("b", {0, 0, 1, 0, now}, router.LoadEpoch("b"));
    };
    sample();
    const auto first = router.Pick("m");
    sample();
    const auto second = router.Pick("m");
    const auto third = router.Pick("m");
    const auto active = router.Status()[0]["half_open_active"].get<int>();
    std::cout << "half-open with healthy low-load peer: picks=" << first->name << ',' << second->name << ','
              << third->name << " active=" << active << " limit=2 immediate backoff=" << backoff << std::endl;
    if (!backoff || first->name != "a" || second->name != "a" || third->name != "b" || active != 2)
        return false;

    router.Report(first->name, true, first->circuit_epoch);
    assert(!router.Pick("m", {"b"}));
    std::this_thread::sleep_for(milliseconds(40));
    const auto next = router.Pick("m");
    assert(next && next->name == "a" && router.Status()[0]["half_open_active"] == 2);
    assert(router.Pick("m")->name == "b");
    router.Report(second->name, false, second->circuit_epoch);
    assert(router.Status()[0]["half_open_active"] == 1 && router.Status()[0]["circuit"] == "HALF_OPEN");
    router.Report(next->name, false, next->circuit_epoch);
    assert(router.Status()[0]["half_open_active"] == 0 && router.Status()[0]["circuit"] == "CLOSED");
    std::cout << "failed probe reopens; late success releases permit; current success closes circuit" << std::endl;
    return true;
}

int main()
{
    const bool epoch_ok = CheckLlamaLoadEpoch();
    const bool probes_ok = CheckLlamaRecoveryProbe();
    assert(epoch_ok && probes_ok);
    CheckLlamaRouting();
    CheckInterleavedModels();
    CheckWeightedRouting();
    modelgate::ModelGateConfig cfg;
    cfg.auth_enabled=false;
    cfg.upstreams.push_back(modelgate::UpstreamConfig{
        "a", "model-a", "http://127.0.0.1:9/v1", "", 1000, true});
    modelgate::ModelGateService service(cfg);

    {
        HttpRequest r;
        r.method = "GET";
        r.path = "/healthz";
        const auto out = service.Handle(r);
        assert(out.status == 200);
        assert(out.body.find("ModelGate") != std::string::npos);
    }
    {
        HttpRequest r;
        r.method = "GET";
        r.path = "/v1/models";
        const auto out = service.Handle(r);
        assert(out.status == 200);
        assert(out.body.find("model-a") != std::string::npos);
    }
    {
        HttpRequest r;
        r.method = "POST";
        r.path = "/v1/chat/completions";
        r.body = "{\"model\":\"missing\",\"messages\":[]}";
        const auto out = service.Handle(r);
        assert(out.status == 404);
    }
    {
        HttpRequest r;
        r.method = "POST";
        r.path = "/v1/chat/completions";
        r.body = "{\"messages\":[]}";
        const auto out = service.Handle(r);
        assert(out.status == 400);
    }
    return 0;
}
