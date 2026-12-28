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
#include <charconv>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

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
            const std::string_view arg = argv[i];
            const auto equals = arg.find('=');
            if (equals == std::string_view::npos)
                continue;
            const auto option = arg.substr(0, equals);
            const auto value = arg.substr(equals + 1);
            if (option == "--bind-host")
            {
                cfg.listen_host = value;
                continue;
            }

            int* field = nullptr;
            if (option == "--port") field = &cfg.listen_port;
            else if (option == "--io") field = &cfg.io_threads;
            else if (option == "--work") field = &cfg.work_threads;
            if (!field)
                continue;

            int parsed = 0;
            const auto end = value.data() + value.size();
            const auto [next, ec] = std::from_chars(value.data(), end, parsed);
            if (ec != std::errc{} || next != end)
            {
                std::cerr << "[ModelGate] config error after CLI overrides: INVALID_CLI_INTEGER ("
                          << option << ")\n";
                return 1;
            }
            *field = parsed;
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
        runtime.work_queue = cfg.work_queue - (cfg.async_intents ? cfg.intent_capacity : 0);
        runtime.control_threads = cfg.control_threads;
        runtime.control_queue = cfg.control_queue;
        runtime.log_path = cfg.log_path;
        runtime.log_level = cfg.log_level == "ERROR" ? 2 : cfg.log_level == "WARN" ? 1 : 0;

        modelgate::ModelGateService service(cfg);
        service.StartHealthChecks();

        Server server(service.WorkBudget());
        std::shared_ptr<Connection::OutputBudget> budget;
        if (cfg.send_global_bytes)
            budget = std::make_shared<Connection::OutputBudget>(cfg.send_global_bytes, cfg.send_tenant_bytes);
        service.SetPoolMetrics([&server, budget]
        { return server.poolMetricsText() + (budget ? budget->metrics() : std::string{}); });
        server.setDrainHandler([&service]{service.Stop();});
        server.setShutdownHandler([&service]{service.BeginStop();});
        server.setcreator([&cfg, budget](int fd, EventLoop* loop)
        {
            auto conn = std::make_shared<Connection>(
                fd, std::make_unique<Channel>(fd), loop,
                std::make_unique<HttpProtocol>(cfg.request_max_bytes));
            std::weak_ptr<Connection> weak=conn;
            conn->setTaskInitializer(
                [weak, &cfg](Task &task, const std::string &peer)
                {
                    if (auto *request = std::any_cast<HttpRequest>(&task.message_))
                    {
                        request->peer_address = peer;
                        if (request->header("x-modelgate-version") == "1" &&
                            request->path.substr(0, request->path.find('?')) == "/v1/chat/completions")
                        {
                            long long epoch = 0;
                            request->client_deadline = modelgate::RequestContext::ClientDeadline(
                                request->header("x-modelgate-deadline-ms"), epoch);
                        }
                        task.enqueued = request->received_at;
                        task.control = request->path.rfind("/admin/", 0) == 0 ||
                                       request->path == "/metrics" || request->path == "/healthz";
                    }
                    task.deadline =
                        task.enqueued + std::chrono::milliseconds(task.control ? cfg.control_timeout_ms
                                                                               : cfg.queue_timeout_ms);
                    const auto *request = std::any_cast<HttpRequest>(&task.message_);
                    auto execution = task.enqueued + std::chrono::milliseconds(cfg.request_timeout_ms);
                    if (request)
                        execution = std::min(execution, request->client_deadline);
                    const bool total_expiry = execution <= task.deadline &&
                        (cfg.dispatch.slots || (request && request->client_deadline != std::chrono::steady_clock::time_point::max()));
                    if (auto c = weak.lock())
                    {
                        task.deadline = std::min(task.deadline, execution);
                        // One bounded grace interval permits a small timeout response to flush.
                        c->setResponseDeadline(execution + std::chrono::milliseconds(100));
                    }
                    const bool keep_alive = request && request->keep_alive;
                    const bool head = request && request->method == "HEAD";
                    task.onExpire_ = [weak, keep_alive, head, total_expiry]
                    {
                        if (auto c = weak.lock())
                        {
                            HttpResponse response;
                            response.status = 503;
                            response.body = "{\"error\":{\"code\":\"QUEUE_TIMEOUT\",\"message\":\"QUEUE_"
                                            "TIMEOUT\",\"type\":\"modelgate_error\"}}";
                            if (total_expiry)
                            {
                                response.status = 504;
                                response.body = R"({"error":{"code":"REQUEST_DEADLINE","message":"REQUEST_DEADLINE","type":"modelgate_error"}})";
                            }
                            c->sendRaw(response.serialize(keep_alive, head));
                            c->finishResponse();
                        }
                    };
                });
            if (budget)
                conn->shareOutput(budget);
            conn->configureReceive(cfg.receive_timeout_ms);
            conn->configureOutput(cfg.send_high_bytes,cfg.slow_client_timeout_ms);
            return conn;
        });
        server.setBusinessHandler([&service](std::shared_ptr<Connection> conn, const std::any& message)
        {
            try
            {
                const auto& req = std::any_cast<const HttpRequest&>(message);
                std::weak_ptr<Connection> weak=conn;
                service.Process(
                    req,
                    [conn](const std::string &bytes)
                    {
                        if (conn->sendRaw(bytes))
                            return true;
                        conn->close();
                        return false;
                    },
                    [conn] { conn->finishResponse(); },
                    [weak]
                    {
                        auto c = weak.lock();
                        return c && c->requestAlive();
                    },
                    [conn](const std::string &bytes) { return conn->trySendRaw(bytes); },
                    [conn] { conn->close(); },
                    [conn](const modelgate::RequestContext &ctx)
                    {
                        conn->bindTenant(ctx.agent_id);
                        conn->setResponseDeadline(ctx.deadline + std::chrono::milliseconds(100));
                    });
            }
            catch (const std::bad_any_cast&)
            {
                HttpResponse response;
                response.status = 500;
                response.body = "{\"error\":\"BAD_MESSAGE_TYPE\"}";
                conn->sendRaw(response.serialize());
                conn->finishResponse(false);
            }
            catch (...)
            {
                conn->close();
                throw;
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
