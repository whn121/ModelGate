#include "ModelGateConfig.h"

#include <cassert>
#include <cstdio>
#include <fstream>
#include <string>

namespace
{
    std::string write_config(const std::string& name, const std::string& body)
    {
        const std::string path = "/tmp/modelgate_config_test_" + name + ".json";
        std::ofstream out(path);
        out << body;
        return path;
    }

    bool load(const std::string& path, modelgate::ModelGateConfig& cfg, std::string& error)
    {
        return modelgate::LoadConfig(path, cfg, error);
    }

    const char* kGood = R"({
      "listen": {"host":"127.0.0.1","port":18080,"io_threads":2,"work_threads":4,
                 "health_interval_ms":1000,"rpm_limit":10,"tpm_limit":1000,"max_concurrency":2},
      "upstreams": [
        {"name":"a-1","model":"m","base_url":"http://127.0.0.1:18081/v1","timeout_ms":1000}
      ]
    })";
}

int main()
{
    std::string error;
    {
        modelgate::ModelGateConfig cfg;
        const auto path = write_config("good", kGood);
        assert(load(path, cfg, error));
        assert(cfg.upstreams.size() == 1);
        std::remove(path.c_str());
    }
    {
        auto body = std::string(kGood);
        const auto dup = body.find("\"upstreams\"");
        body.insert(body.find(']', dup), ", {\"name\":\"a-1\",\"model\":\"m\",\"base_url\":\"http://127.0.0.1:18082/v1\"}");
        modelgate::ModelGateConfig cfg;
        const auto path = write_config("duplicate", body);
        assert(!load(path, cfg, error));
        assert(error == "DUPLICATE_UPSTREAM_NAME");
        std::remove(path.c_str());
    }
    {
        auto body = std::string(kGood);
        const auto pos = body.find("http://127.0.0.1:18081/v1");
        body.replace(pos, std::string("http://127.0.0.1:18081/v1").size(), "ftp://127.0.0.1/v1");
        modelgate::ModelGateConfig cfg;
        const auto path = write_config("url", body);
        assert(!load(path, cfg, error));
        assert(error == "INVALID_UPSTREAM_URL");
        std::remove(path.c_str());
    }
    {
        auto body = std::string(kGood);
        const auto pos = body.find("\"io_threads\":2");
        body.replace(pos, std::string("\"io_threads\":2").size(), "\"io_threads\":0");
        modelgate::ModelGateConfig cfg;
        const auto path = write_config("threads", body);
        assert(!load(path, cfg, error));
        assert(error == "INVALID_THREAD_COUNT");
        std::remove(path.c_str());
    }
    {
        auto body = std::string(kGood);
        const auto pos = body.find("\"rpm_limit\":10");
        body.replace(pos, std::string("\"rpm_limit\":10").size(), "\"rpm_limit\":-1");
        modelgate::ModelGateConfig cfg;
        const auto path = write_config("limit", body);
        assert(!load(path, cfg, error));
        assert(error == "INVALID_LIMIT");
        std::remove(path.c_str());
    }
    {
        auto body = std::string(kGood);
        const auto pos = body.find("\"health_interval_ms\":1000");
        body.replace(pos, std::string("\"health_interval_ms\":1000").size(), "\"health_interval_ms\":0");
        modelgate::ModelGateConfig cfg;
        const auto path = write_config("health", body);
        assert(!load(path, cfg, error));
        assert(error == "INVALID_HEALTH_INTERVAL");
        std::remove(path.c_str());
    }
    for (const std::string bad_url : {"http://:", "http://127.0.0.1:/v1",
                                      "http://127.0.0.1:70000/v1",
                                      "http://127.0.0.1:abc/v1"})
    {
        auto body = std::string(kGood);
        const auto pos = body.find("http://127.0.0.1:18081/v1");
        body.replace(pos, std::string("http://127.0.0.1:18081/v1").size(), bad_url);
        modelgate::ModelGateConfig cfg;
        const auto path = write_config("url_edge", body);
        assert(!load(path, cfg, error));
        assert(error == "INVALID_UPSTREAM_URL");
        std::remove(path.c_str());
    }
    for(const auto& value : {"1.5", "4294967298", "\"2\""}) {
        auto body=std::string(kGood);auto pos=body.find("\"io_threads\":2");
        body.replace(pos,std::string("\"io_threads\":2").size(),std::string("\"io_threads\":")+value);
        modelgate::ModelGateConfig cfg;auto path=write_config("narrowing",body);
        assert(!load(path,cfg,error));std::remove(path.c_str());
    }
    return 0;
}
