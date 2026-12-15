#include "ModelGateService.h"
#include "HttpRequest.h"

#include <cassert>
#include <string>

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
    router.UpdateLoad("a", LlamaLoadSample{0, 1, 1, 0.6, now});
    router.UpdateLoad("b", LlamaLoadSample{0, 1, 1, 0.1, now - seconds(6)});
    assert(router.Pick("m")->name == "b"); // Stale peer makes the whole set fall back.
    router.UpdateLoad("b", LlamaLoadSample{0, 1, 1, 0.1, now});
    assert(router.Pick("m")->name == "b"); // Active context breaks the processing tie.
    assert(router.Pick("m")->name == "a"); // A dispatch since the scrape raises the next score.
    router.UpdateLoad("a", LlamaLoadSample{2, 1, 1, 0.0, now + microseconds(1)});
    router.UpdateLoad("b", LlamaLoadSample{0, 1, 1, 0.7, now + microseconds(1)});
    assert(router.Pick("m")->name == "b"); // Deferred requests outweigh context pressure here.
    assert(router.Pick("m", {"b"})->name == "a");
    router.Report("b", true);
    assert(router.Pick("m")->name == "a");
    assert(router.RoutingMetrics().find("weighted_fallback_picks_total 2") != std::string::npos);
}

int main()
{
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
