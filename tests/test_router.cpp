#include "ModelGateService.h"
#include "HttpRequest.h"

#include <cassert>
#include <string>

int main()
{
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
