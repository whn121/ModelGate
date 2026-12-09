#include "ModelGateService.h"

#include "UpstreamClient.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <iomanip>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace modelgate
{
    namespace
    {
        std::string chunk(const char* data, std::size_t size)
        {
            std::ostringstream oss;
            oss << std::hex << size << "\r\n";
            oss.write(data, static_cast<std::streamsize>(size));
            oss << "\r\n";
            return oss.str();
        }

        const char* kSseHeaders =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/event-stream; charset=utf-8\r\n"
            "Cache-Control: no-cache\r\n"
            "Connection: close\r\n"
            "Transfer-Encoding: chunked\r\n\r\n";

        double now_seconds()
        {
            return std::chrono::duration<double>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
        }

        bool retryable_status(int status)
        {
            return status == 429 || status == 500 || status == 502 ||
                   status == 503 || status == 504;
        }
    }

    ModelGateService::ModelGateService(ModelGateConfig config)
        : config_(std::move(config)), registry_(config_.upstreams)
    {
        if (config_.rpm_limit > 0)
            rpm_ = std::make_unique<TokenBucket>(config_.rpm_limit, config_.rpm_limit / 60.0);
        if (config_.tpm_limit > 0)
            tpm_ = std::make_unique<TokenBucket>(config_.tpm_limit, config_.tpm_limit / 60.0);
    }

    ModelGateService::~ModelGateService()
    {
        stop_health_ = true;
        if (health_thread_.joinable()) health_thread_.join();
    }

    void ModelGateService::StartHealthChecks()
    {
        if (health_started_) return;
        health_started_ = true;
        stop_health_ = false;
        health_thread_ = std::thread([this] { HealthLoop(); });
    }

    void ModelGateService::HealthLoop()
    {
        const int interval = std::max(200, config_.health_interval_ms);
        while (!stop_health_)
        {
            for (const auto& upstream : registry_.All())
            {
                if (!upstream.enabled) continue;
                registry_.MarkHealthy(upstream.name, UpstreamClient::Probe(upstream));
            }
            for (int i = 0; i < interval / 100 && !stop_health_; ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }

    HttpResponse ModelGateService::JsonError(int status, const std::string& code) const
    {
        HttpResponse r;
        r.status = status;
        r.body = nlohmann::json{{"error", code}}.dump();
        return r;
    }

    bool ModelGateService::AcquireQuota(std::size_t bytes, std::string& error)
    {
        if (config_.max_concurrency > 0)
        {
            const int current = active_.fetch_add(1);
            if (current >= config_.max_concurrency)
            {
                active_.fetch_sub(1);
                rate_limited_total_.fetch_add(1);
                error = "CONCURRENCY_LIMIT";
                return false;
            }
        }
        else
        {
            active_.fetch_add(1);
        }

        const double now = now_seconds();
        if (rpm_ && !rpm_->tryAcquire(now))
        {
            active_.fetch_sub(1);
            rate_limited_total_.fetch_add(1);
            error = "RPM_LIMIT";
            return false;
        }
        if (tpm_)
        {
            const double cost = std::max<std::size_t>(1, bytes / 4);
            if (!tpm_->tryAcquire(now, cost))
            {
                active_.fetch_sub(1);
                rate_limited_total_.fetch_add(1);
                error = "TPM_LIMIT";
                return false;
            }
        }
        requests_total_.fetch_add(1);
        return true;
    }

    void ModelGateService::ReleaseQuota()
    {
        active_.fetch_sub(1);
    }

    std::string ModelGateService::MetricsText() const
    {
        std::ostringstream os;
        os << "# HELP modelgate_requests_total Requests entering chat handling\n";
        os << "# TYPE modelgate_requests_total counter\n";
        os << "modelgate_requests_total " << requests_total_.load() << "\n";
        os << "modelgate_success_total " << success_total_.load() << "\n";
        os << "modelgate_failed_total " << failed_total_.load() << "\n";
        os << "modelgate_rate_limited_total " << rate_limited_total_.load() << "\n";
        os << "modelgate_upstream_error_total " << upstream_error_total_.load() << "\n";
        os << "modelgate_stream_total " << stream_total_.load() << "\n";
        os << "modelgate_active_requests " << active_.load() << "\n";
        os << "modelgate_upstreams " << registry_.Size() << "\n";
        os << "modelgate_upstreams_healthy " << registry_.HealthyCount() << "\n";
        os << "modelgate_rpm_limit " << config_.rpm_limit << "\n";
        os << "modelgate_tpm_limit " << config_.tpm_limit << "\n";
        os << "modelgate_max_concurrency " << config_.max_concurrency << "\n";
        return os.str();
    }

    bool ModelGateService::WantsStream(const HttpRequest& request) const
    {
        if (request.method != "POST" || request.path != "/v1/chat/completions") return false;
        try
        {
            const auto body = nlohmann::json::parse(request.body);
            return body.is_object() && body.value("stream", false) == true;
        }
        catch (...) { return false; }
    }

    HttpResponse ModelGateService::Chat(const HttpRequest& request)
    {
        std::string quota_error;
        if (!AcquireQuota(request.body.size(), quota_error))
            return JsonError(429, quota_error);
        auto guard = std::shared_ptr<void>(nullptr, [this](void*) { ReleaseQuota(); });

        nlohmann::json body;
        try { body = nlohmann::json::parse(request.body); }
        catch (const nlohmann::json::exception&) { failed_total_.fetch_add(1); return JsonError(400, "BAD_JSON"); }
        if (!body.is_object() || !body.contains("model") || !body["model"].is_string())
        {
            failed_total_.fetch_add(1);
            return JsonError(400, "MISSING_MODEL");
        }
        const std::string model = body["model"].get<std::string>();
        if (!registry_.HasModel(model))
        {
            failed_total_.fetch_add(1);
            return JsonError(404, "MODEL_NOT_FOUND");
        }

        std::vector<std::string> tried;
        std::string last_error = "NO_HEALTHY_UPSTREAM";
        int last_status = 0;
        std::string last_body;
        std::string last_upstream;
        for (;;)
        {
            const auto upstream = registry_.Pick(model, tried);
            if (!upstream) break;
            const auto result = UpstreamClient::Complete(*upstream, request.body);
            if (result.transport_ok)
            {
                if (retryable_status(result.status))
                {
                    tried.push_back(upstream->name);
                    last_status = result.status;
                    last_body = result.body;
                    last_upstream = upstream->name;
                    last_error = "UPSTREAM_HTTP_" + std::to_string(result.status);
                    continue;
                }
                HttpResponse r;
                r.status = result.status;
                r.body = result.body;
                r.content_type = "application/json";
                r.headers.push_back({"X-ModelGate-Upstream", upstream->name});
                if (r.status >= 200 && r.status < 300) success_total_.fetch_add(1);
                else failed_total_.fetch_add(1);
                return r;
            }
            tried.push_back(upstream->name);
            registry_.MarkHealthy(upstream->name, false);
            upstream_error_total_.fetch_add(1);
            last_error = result.error;
        }
        failed_total_.fetch_add(1);
        if (last_status >= 300)
        {
            HttpResponse r;
            r.status = last_status;
            r.body = last_body;
            r.content_type = "application/json";
            r.headers.push_back({"X-ModelGate-Upstream", last_upstream});
            r.headers.push_back({"X-ModelGate-Tried", std::to_string(tried.size())});
            return r;
        }
        if (tried.empty()) return JsonError(503, "NO_HEALTHY_UPSTREAM");
        const int status = (last_error == "UPSTREAM_TIMEOUT") ? 504 : 502;
        HttpResponse r = JsonError(status, last_error);
        r.headers.push_back({"X-ModelGate-Tried", std::to_string(tried.size())});
        return r;
    }

    std::optional<HttpResponse> ModelGateService::HandleStream(
        const HttpRequest& request,
        const std::function<bool(const std::string&)>& sink)
    {
        std::string quota_error;
        if (!AcquireQuota(request.body.size(), quota_error))
            return JsonError(429, quota_error);
        auto guard = std::shared_ptr<void>(nullptr, [this](void*) { ReleaseQuota(); });
        stream_total_.fetch_add(1);

        nlohmann::json body;
        try { body = nlohmann::json::parse(request.body); }
        catch (const nlohmann::json::exception&) { failed_total_.fetch_add(1); return JsonError(400, "BAD_JSON"); }
        if (!body.is_object() || !body.contains("model") || !body["model"].is_string())
        {
            failed_total_.fetch_add(1);
            return JsonError(400, "MISSING_MODEL");
        }
        const std::string model = body["model"].get<std::string>();
        if (!registry_.HasModel(model))
        {
            failed_total_.fetch_add(1);
            return JsonError(404, "MODEL_NOT_FOUND");
        }

        std::vector<std::string> tried;
        std::string last_error = "NO_HEALTHY_UPSTREAM";
        int last_status = 0;
        std::string last_body;
        std::string last_upstream;
        for (;;)
        {
            const auto upstream = registry_.Pick(model, tried);
            if (!upstream) break;

            const auto result = UpstreamClient::Stream(
                *upstream, request.body,
                [&](int status, const std::string&) {
                    if (status < 200 || status >= 300) return false;
                    return sink(kSseHeaders);
                },
                [&](const char* data, std::size_t size) {
                    return sink(chunk(data, size));
                });

            if (result.ok)
            {
                sink("0\r\n\r\n");
                success_total_.fetch_add(1);
                return std::nullopt;
            }
            if (result.headers_sent)
            {
                const std::string error_event =
                    "event: error\ndata: upstream stream ended before completion\n\n";
                sink(chunk(error_event.data(), error_event.size()));
                sink("0\r\n\r\n");
                failed_total_.fetch_add(1);
                return std::nullopt;
            }
            if (result.status >= 300)
            {
                if (retryable_status(result.status))
                {
                    tried.push_back(upstream->name);
                    last_status = result.status;
                    last_body = result.body;
                    last_upstream = upstream->name;
                    last_error = "UPSTREAM_HTTP_" + std::to_string(result.status);
                    continue;
                }
                HttpResponse r;
                r.status = result.status;
                r.body = result.body;
                r.content_type = "application/json";
                r.headers.push_back({"X-ModelGate-Upstream", upstream->name});
                failed_total_.fetch_add(1);
                return r;
            }
            tried.push_back(upstream->name);
            registry_.MarkHealthy(upstream->name, false);
            upstream_error_total_.fetch_add(1);
            last_error = result.error;
        }
        failed_total_.fetch_add(1);
        if (last_status >= 300)
        {
            HttpResponse r;
            r.status = last_status;
            r.body = last_body;
            r.content_type = "application/json";
            r.headers.push_back({"X-ModelGate-Upstream", last_upstream});
            r.headers.push_back({"X-ModelGate-Tried", std::to_string(tried.size())});
            return r;
        }
        if (tried.empty()) return JsonError(503, "NO_HEALTHY_UPSTREAM");
        const int status = (last_error == "UPSTREAM_TIMEOUT") ? 504 : 502;
        return JsonError(status, last_error);
    }

    HttpResponse ModelGateService::Handle(const HttpRequest& request)
    {
        if (request.method == "GET" && request.path == "/metrics")
        {
            HttpResponse r;
            r.content_type = "text/plain; version=0.0.4";
            r.body = MetricsText();
            return r;
        }

        if (request.method == "GET" && request.path == "/healthz")
        {
            HttpResponse r;
            nlohmann::json body{{"ok", true}, {"service", "ModelGate"},
                                {"phase", "p1-sse"},
                                {"upstreams", registry_.Size()},
                                {"healthy", registry_.HealthyCount()},
                                {"active", active_.load()},
                                {"models", registry_.Models()}};
            r.body = body.dump();
            return r;
        }

        if (request.method == "GET" && request.path == "/v1/models")
        {
            HttpResponse r;
            nlohmann::json models = nlohmann::json::array();
            for (const auto& name : registry_.Models())
                models.push_back({{"id", name}, {"object", "model"}});
            r.body = nlohmann::json{{"object", "list"}, {"data", models}}.dump();
            return r;
        }

        if (request.path != "/v1/chat/completions")
            return JsonError(404, "NOT_FOUND");
        if (request.method != "POST")
            return JsonError(405, "METHOD_NOT_ALLOWED");
        return Chat(request);
    }
}
