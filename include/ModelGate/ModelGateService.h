#pragma once

#include "HttpRequest.h"
#include "HttpResponse.h"
#include "ModelGateConfig.h"
#include "UpstreamRegistry.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>

#include "Common/TokenBucket.h"

namespace modelgate
{
    class ModelGateService
    {
    public:
        explicit ModelGateService(ModelGateConfig config);
        ~ModelGateService();

        ModelGateService(const ModelGateService&) = delete;
        ModelGateService& operator=(const ModelGateService&) = delete;

        void StartHealthChecks();
        HttpResponse Handle(const HttpRequest& request);
        bool WantsStream(const HttpRequest& request) const;
        std::optional<HttpResponse> HandleStream(
            const HttpRequest& request,
            const std::function<bool(const std::string&)>& sink);

    private:
        void HealthLoop();
        HttpResponse Chat(const HttpRequest& request);
        HttpResponse JsonError(int status, const std::string& code) const;
        bool AcquireQuota(std::size_t bytes, std::string& error);
        void ReleaseQuota();
        std::string MetricsText() const;

        ModelGateConfig config_;
        UpstreamRegistry registry_;
        std::atomic<bool> stop_health_{false};
        std::thread health_thread_;
        bool health_started_{false};

        std::unique_ptr<TokenBucket> rpm_;
        std::unique_ptr<TokenBucket> tpm_;
        std::atomic<int> active_{0};
        std::atomic<std::uint64_t> requests_total_{0};
        std::atomic<std::uint64_t> success_total_{0};
        std::atomic<std::uint64_t> failed_total_{0};
        std::atomic<std::uint64_t> rate_limited_total_{0};
        std::atomic<std::uint64_t> upstream_error_total_{0};
        std::atomic<std::uint64_t> stream_total_{0};
    };
}
