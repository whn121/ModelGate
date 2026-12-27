#include "Logger/AsyncLogger.h"
#include "ModelGateService.h"

namespace modelgate
{
using json = nlohmann::json;

void ModelGateService::FinishAttempt(RequestContext &ctx, int status, bool not_sent, bool usage_final)
{
    if (!initial_.usage_ledger)
        return;
    if (!usage_final)
        ctx.usage = nullptr; // In particular, SSE closed without DONE cannot prove final usage.
    const auto *state = ctx.usage.is_object() ? "confirmed" : not_sent ? "not_sent" : "unknown";
    ctx.metered_attempts.push_back(
        {{"number", ctx.upstream_attempts}, {"status", status}, {"state", state}, {"usage", ctx.usage}});
}
void ModelGateService::Finalize(const std::shared_ptr<RequestContext> &c, const std::shared_ptr<Lease> &lease,
                                int status, const std::string &error)
{
    if (!c->Finish())
        return;
    const bool cancelled = c->cancelled.load();
    const bool success = status >= 200 && status < 300;
    const auto latency =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - c->start).count();
    latency_us_ += static_cast<long long>(latency * 1000);
    ++latency_count_;
    if (lease)
    {
        --active_;
        if (c->stream)
            --stream_active_;
    }
    if (cancelled)
        ++cancelled_;
    else if (success)
        ++success_;
    else
    {
        ++failed_;
        if (status == 429)
            ++limited_;
    }
    if (c->client_claimed && c->client_retryable && !lease && !c->upstream_attempts)
    {
        const auto begin = c->TraceEnabled() ? RequestContext::Clock::now() : RequestContext::Clock::time_point{};
        const bool marked = persistence_.MarkClientRefused(c->request_id);
        if (c->TraceEnabled())
            c->Trace(marked ? "refusal_recorded" : "refusal_unconfirmed", 0, begin);
    }
    bool settled = false;
    long long actual = 0;
    if (lease)
    {
        const auto start = std::chrono::steady_clock::now();
        actual = c->usage.is_object() ? c->usage.at("total_tokens").get<long long>() : -1;
        if (initial_.usage_ledger)
        {
            // One reservation belongs to the request. Safe pre-connect attempts cost zero;
            // an unobserved attempt retains the reservation instead of manufacturing a refund.
            actual = c->metered_attempts.size() == static_cast<std::size_t>(c->upstream_attempts) ? 0 : -1;
            for (const auto &attempt : c->metered_attempts)
            {
                if (actual < 0 || attempt.at("state") == "unknown")
                {
                    actual = -1;
                    break;
                }
                if (attempt.at("state") == "confirmed")
                    actual += attempt.at("usage").at("total_tokens").get<long long>();
            }
        }
        settled = traffic_.Release(lease, actual);
        if (c->TraceEnabled())
            c->Trace("settlement", 0, start);
        quota_release_.Observe(
            std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
    }
    if (c->dispatched)
        dispatch_->Settle(*c, c->upstream_attempts ? actual : 0);
    if (c->usage.is_object())
    {
        ++usage_requests_;
        prompt_tokens_ += c->usage.at("prompt_tokens").get<long long>();
        completion_tokens_ += c->usage.at("completion_tokens").get<long long>();
        total_tokens_ += c->usage.at("total_tokens").get<long long>();
    }
    {
        std::lock_guard<std::mutex> g(metrics_mutex_);
        latencies_.push_back(latency);
        if (latencies_.size() > 8192)
            latencies_.pop_front();
    }
    const auto *name = cancelled ? "CANCELLED" : success ? "COMPLETED" : status == 504 ? "TIMEOUT" : "FAILED";
    json record = {{"request_id", c->request_id},
                   {"agent_id", c->agent_id},
                   {"model", c->model},
                   {"upstream_id", c->upstream_id},
                   {"request_time", c->request_time},
                   {"finish_time", UnixMillis()},
                   {"http_status", status},
                   {"state", name},
                   {"error", error},
                   {"stream", c->stream},
                   {"traffic_class", c->batch ? "batch" : "online"},
                   {"latency_ms", latency},
                   {"cancel_reason", cancelled ? error : ""},
                   {"usage", c->usage},
                   {"usage_source", c->usage.is_object() ? "upstream" : "unavailable"}};
    if (c->dispatched)
        record["dispatch"] = {{"order", c->dispatch_order}, {"estimate", c->estimate},
                              {"actual", c->upstream_attempts ? actual : 0}, {"weight", c->token_weight}};
    if (c->client_claimed && success && !cancelled && settled && c->usage.is_object() &&
        c->upstream_attempts == 1 &&
        (!initial_.usage_ledger || (c->metered_attempts.size() == 1 &&
                                   c->metered_attempts.front().at("state") == "confirmed")))
        record["client_settled"] = true;
    if (!c->metered_attempts.empty())
        record["metered_attempts"] = std::move(c->metered_attempts);
    persistence_.Enqueue(std::move(record));
    LOG_INFO((json{{"event", "request_finalized"},
                   {"request_id", c->request_id},
                   {"agent_id", c->agent_id},
                   {"model", c->model},
                   {"upstream", c->upstream_id},
                   {"upstream_attempts", c->upstream_attempts},
                   {"last_switch_reason", c->last_switch_reason},
                   {"response_committed", c->response_committed},
                   {"status", status},
                   {"state", name},
                   {"error", error},
                   {"latency_ms", latency}}
                  .dump()));
    ++audit_total_;
}
} // namespace modelgate
