#include "Common/Config.h"
#include "HttpProtocol.h"
#include "HttpResponse.h"
#include "ModelGateConfig.h"
#include "ModelGateService.h"
#include "Net/Connection.h"
#include "Reactor/Channel.h"
#include "Server/Server.h"

#include <algorithm>
#include <any>
#include <iostream>
#include <memory>
#include <optional>
#include <string>

int main(int argc, char* argv[])
{
    try
    {
        std::string config_path = "config/modelgate.example.json";
        for (int i = 1; i < argc; ++i)
        {
            const std::string arg = argv[i];
            if (arg.rfind("--config=", 0) == 0) config_path = arg.substr(9);
            else if (arg == "--config" && i + 1 < argc) config_path = argv[++i];
        }

        modelgate::ModelGateConfig cfg;
        std::string error;
        if (!modelgate::LoadConfig(config_path, cfg, error))
        {
            std::cerr << "[ModelGate] config error: " << error << " (" << config_path << ")\n";
            return 1;
        }

        for (int i = 1; i < argc; ++i)
        {
            const std::string arg = argv[i];
            if (arg.rfind("--port=", 0) == 0) cfg.listen_port = std::stoi(arg.substr(7));
            else if (arg.rfind("--bind-host=", 0) == 0) cfg.listen_host = arg.substr(12);
            else if (arg.rfind("--io=", 0) == 0) cfg.io_threads = std::stoi(arg.substr(5));
            else if (arg.rfind("--work=", 0) == 0) cfg.work_threads = std::stoi(arg.substr(7));
        }

        if (!modelgate::ValidateConfig(cfg, error))
        {
            std::cerr << "[ModelGate] config error after CLI overrides: " << error << '\n';
            return 1;
        }

        auto& runtime = Config::instance();
        runtime.port = static_cast<uint16_t>(cfg.listen_port);
        runtime.bind_host = cfg.listen_host;
        runtime.io_threads = std::max(1, cfg.io_threads);
        runtime.work_threads = std::max(1, cfg.work_threads);
        runtime.work_queue = cfg.work_queue;
        runtime.log_path=cfg.log_path;runtime.log_level=cfg.log_level=="ERROR"?2:cfg.log_level=="WARN"?1:0;

        modelgate::ModelGateService service(cfg);
        service.StartHealthChecks();

        Server server;
        server.setDrainHandler([&service]{service.Stop();});
        server.setShutdownHandler([&service]{service.BeginStop();});
        server.setcreator([&cfg](int fd, EventLoop* loop)
        {
            auto conn = std::make_shared<Connection>(
                fd, std::make_unique<Channel>(fd), loop,
                std::make_unique<HttpProtocol>(cfg.request_max_bytes));
            conn->configureOutput(cfg.send_high_bytes,cfg.slow_client_timeout_ms);
            return conn;
        });
        server.setBusinessHandler([&service](std::shared_ptr<Connection> conn, const std::any& message)
        {
            try
            {
                const auto& req = std::any_cast<const HttpRequest&>(message);
                std::weak_ptr<Connection> weak=conn;
                service.Process(req,[conn](const std::string& bytes){return conn->sendRaw(bytes);},
                    [conn]{conn->finishResponse();},[weak]{auto c=weak.lock();return c && c->requestAlive();});
            }
            catch (const std::bad_any_cast&)
            {
                HttpResponse response;
                response.status = 500;
                response.body = "{\"error\":\"BAD_MESSAGE_TYPE\"}";
                conn->sendRaw(response.serialize());
                conn->finishResponse();
            }
        });

        std::cerr << "[ModelGate] listening on " << cfg.listen_host << ':' << cfg.listen_port
                  << ", upstreams=" << cfg.upstreams.size() << '\n';
        const bool ok = server.start();
        server.stop();
        return ok ? 0 : 1;
    }
    catch (const std::exception& e)
    {
        std::cerr << "[ModelGate] fatal: " << e.what() << '\n';
        return 1;
    }
}
