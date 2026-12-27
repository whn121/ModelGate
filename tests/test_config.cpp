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
        assert(!cfg.routing.llama_least_load);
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
    {
        auto json = nlohmann::json::parse(kGood);
        json["routing"] = {{"policy", "llama_least_load"}, {"sample_interval_ms", 500},
                           {"sample_stale_ms", 1500}};
        modelgate::ModelGateConfig cfg;
        assert(modelgate::ParseConfig(json, cfg, error));
        assert(cfg.routing.llama_least_load && cfg.routing.sample_stale_ms == 1500);
        assert(modelgate::ConfigJson(cfg)["routing"] == json["routing"]);
        json["routing"]["sample_stale_ms"] = 999;
        assert(!modelgate::ParseConfig(json, cfg, error));
        json["routing"]["sample_stale_ms"] = 1500;
        json["routing"]["policy"] = "unknown";
        assert(!modelgate::ParseConfig(json, cfg, error));
    }
    {
        auto json = nlohmann::json::parse(kGood);
        json["routing"] = {{"policy", "llama_pressure"}, {"require_kv", true}, {"running_weight", 3}};
        json["traffic"] = {{"dispatch_slots", 2}, {"dispatch_queue", 5}, {"token_fair", true},
                           {"service_ms", 80}, {"send_tenant_bytes", 32768}, {"send_global_bytes", 65536}};
        modelgate::ModelGateConfig cfg, copy;
        assert(modelgate::ParseConfig(json, cfg, error));
        assert(modelgate::ParseConfig(modelgate::ConfigJson(cfg), copy, error));
        assert(copy.routing.pressure && copy.routing.require_kv && copy.routing.running_weight == 3);
        assert(copy.dispatch.fair && copy.dispatch.service_ms == 80 && copy.send_global_bytes == 65536);
        for (auto key : {"dispatch_slots", "dispatch_queue", "send_global_bytes", "send_tenant_bytes"})
        {
            auto invalid = json;
            invalid["traffic"][key] = 0;
            assert(!modelgate::ParseConfig(invalid, cfg, error));
        }
        json["routing"]["queue_weight"] = 0;
        assert(!modelgate::ParseConfig(json, cfg, error));
    }
    {
        auto json = nlohmann::json::parse(kGood);
        modelgate::ModelGateConfig cfg;
        for (int hours : {0, 24, 8760})
        {
            json["audit"]["idempotency_retention_hours"] = hours;
            assert(modelgate::ParseConfig(json, cfg, error));
            assert(modelgate::ConfigJson(cfg)["audit"]["idempotency_retention_hours"] == hours);
        }
        assert(cfg.idempotency_cleanup_batch == 0);
        for (int batch : {0, 1, 500})
        {
            json["audit"]["idempotency_cleanup_batch"] = batch;
            assert(modelgate::ParseConfig(json, cfg, error));
            assert(modelgate::ConfigJson(cfg)["audit"]["idempotency_cleanup_batch"] == batch);
        }
        for (auto invalid : nlohmann::json::array({-1, 501, 1.5, true, "1"}))
        {
            json["audit"]["idempotency_cleanup_batch"] = invalid;
            assert(!modelgate::ParseConfig(json, cfg, error));
        }
        json["audit"].erase("idempotency_cleanup_batch");
        for (int hours : {-1, 23, 8761})
        {
            json["audit"]["idempotency_retention_hours"] = hours;
            assert(!modelgate::ParseConfig(json, cfg, error));
        }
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
    {
        modelgate::ModelGateConfig config;std::string error;
        auto path=write_config("roundtrip",kGood);assert(load(path,config,error));std::remove(path.c_str());
        config.redis.pool_size=7;config.control_threads=3;config.config_poll_ms=123;config.config_stale_ms=500;
        config.models=nlohmann::json::array({{{"name","m"},{"enabled",true},{"max_completion_tokens",16},{"context_tokens",128}}});
        auto j=modelgate::ConfigJson(config);modelgate::ModelGateConfig loaded;
        assert(modelgate::ParseConfig(j,loaded,error));assert(loaded.redis.pool_size==7 && loaded.control_threads==3 && loaded.config_poll_ms==123);
        j["config_sync"]["poll_ms"]=4294967396ULL;assert(!modelgate::ParseConfig(j,loaded,error));
        j=modelgate::ConfigJson(config);j["redis"]["pool_size"]=0;assert(!modelgate::ParseConfig(j,loaded,error));
        j=modelgate::ConfigJson(config);j["models"][0]["max_completion_tokens"]=129;assert(!modelgate::ParseConfig(j,loaded,error));
        j=modelgate::ConfigJson(config);j["audit"]["wal"]["enabled"]=true;assert(!modelgate::ParseConfig(j,loaded,error));
    }
    {
        modelgate::ModelGateConfig config, parsed;
        std::string error;
        auto j = nlohmann::json::parse(kGood);
        j["traffic"] = {{"receive_timeout_ms", 99}, {"rpm_burst", 1}};
        assert(!modelgate::ParseConfig(j, parsed, error));
        j["traffic"]["receive_timeout_ms"] = 300;
        j["traffic"]["rpm_burst"] = 0;
        assert(!modelgate::ParseConfig(j, parsed, error));
        j["traffic"]["rpm_burst"] = 3;
        assert(modelgate::ParseConfig(j, parsed, error));
        assert(parsed.rpm_burst == 3 && parsed.receive_timeout_ms == 300);
        auto roundtrip = modelgate::ConfigJson(parsed);
        assert(modelgate::ParseConfig(roundtrip, config, error));
        assert(config.rpm_burst == 3 && config.receive_timeout_ms == 300);
        j["models"] = {{{"name", "m"}, {"padding", std::string(modelgate::MaxDynamicConfigBytes, 'x')}}};
        assert(!modelgate::ParseConfig(j, parsed, error));
        assert(error == "CONFIG_TOO_LARGE");
    }
    std::puts("Evidence: invalid upstream URLs rejected; rpm_burst=3 and receive_timeout_ms=300 survive round-trip; "
              "oversized configuration rejected");
    return 0;
}
