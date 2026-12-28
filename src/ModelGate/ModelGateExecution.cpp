#include "ModelGateService.h"
#include "UpstreamClient.h"

#include <charconv>
#include <utility>

namespace modelgate
{
using json = nlohmann::json;

namespace
{
std::string UpstreamBody(const UpstreamConfig &upstream, const std::string &body)
{
    auto request = json::parse(body);
    request["model"] = upstream.served_model;
    return request.dump();
}
std::string Chunk(const std::string &s)
{
    char digits[2 * sizeof(std::size_t)];
    const auto converted = std::to_chars(digits, digits + sizeof digits, s.size(), 16);
    std::string out;
    out.reserve(static_cast<std::size_t>(converted.ptr - digits) + 4 + s.size());
    out.append(digits, converted.ptr);
    out += "\r\n";
    out += s;
    out += "\r\n";
    return out;
}
std::string CommitStream(RequestContext &ctx)
{
    // Attempting to emit headers is a no-retry boundary, even if the sink fails.
    ctx.response_committed = true;
    return "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream; "
           "charset=utf-8\r\nCache-Control: no-cache\r\n" +
           std::string(ctx.keep_alive ? "" : "Connection: close\r\n") +
           "Transfer-Encoding: chunked\r\nX-Request-Id: " + ctx.request_id +
           "\r\nX-ModelGate-Upstream: " + ctx.upstream_id + "\r\n\r\n";
}
bool RetryAttempt(RequestContext &ctx, const ModelGateConfig &cfg, std::size_t tried, bool safe, int status,
                  const std::string &retry_after)
{
    if (ctx.client_claimed) // One gateway attempt even with retry_http_errors enabled.
        return false;
    if (!ctx.task_id.empty() && (!safe || tried > static_cast<std::size_t>(ctx.retries)))
        return false;
    if (ctx.response_committed || tried >= static_cast<std::size_t>(cfg.retry_attempts) ||
        tried >= cfg.upstreams.size())
        return false;
    if (safe || (cfg.retry_http_errors && retry_after.empty() && (status == 429 || status >= 500)))
    {
        ctx.last_switch_reason = safe ? "connect_failure" : "http_error_opt_in";
        return true;
    }
    return false;
}
} // namespace

bool ModelGateService::StartAttempt(RequestContext &ctx, const UpstreamConfig &upstream, const Lease &lease,
                                    bool persisted)
{
    const int next = ctx.upstream_attempts + 1;
    if (!persisted && initial_.usage_ledger && !persistence_.BeginUsageAttempt(ctx, upstream.name, next, lease.budget))
        return false;
    ctx.upstream_attempts = next;
    ctx.upstream_id = upstream.name;
    ctx.usage = nullptr;
    if ((persisted && (stopping_ || ctx.cancelled || ctx.terminal)) || !ctx.LeaseAlive() || !ctx.client_alive() ||
        std::chrono::steady_clock::now() >= ctx.deadline ||
        (persisted && RequestContext::Clock::now() >= ctx.start + std::chrono::milliseconds(initial_.queue_timeout_ms)))
    {
        FinishAttempt(ctx, 0, true, false);
        return false;
    }
    ++upstream_requests_;
    return true;
}
void ModelGateService::ObserveUpstream(const UpstreamTimings &t, std::chrono::steady_clock::time_point start)
{
    if (t.connect > 0)
        upstream_connect_.Observe(t.connect);
    if (t.first_byte > 0)
        upstream_first_byte_.Observe(t.first_byte);
    if (t.first_body > 0)
        upstream_first_body_.Observe(t.first_body);
    upstream_total_.Observe(t.total);
    upstream_latency_us_ +=
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start)
            .count();
    ++upstream_completed_;
}
// Admission owns its permits across every attempt and through terminal bookkeeping. Only one
// attempt is live at a time: Process starts it; curl hands ownership to the completion worker.
struct ModelGateService::AsyncStream : std::enable_shared_from_this<AsyncStream>
{
    ModelGateService &service;
    std::shared_ptr<RequestContext> ctx;
    std::shared_ptr<Snapshot> snapshot;
    std::shared_ptr<Lease> lease;
    std::shared_ptr<AdmissionPermit> permit, batch_permit;
    std::string body, pending_header;
    Sink sink, try_sink;
    std::function<void()> done, abort_output;
    std::vector<std::string> tried;

    AsyncStream(ModelGateService &service, std::shared_ptr<RequestContext> ctx,
                std::shared_ptr<Snapshot> snapshot, std::shared_ptr<Lease> lease,
                std::shared_ptr<AdmissionPermit> permit, std::shared_ptr<AdmissionPermit> batch_permit,
                std::string body, Sink sink, Sink try_sink, std::function<void()> done,
                std::function<void()> abort_output)
        : service(service), ctx(std::move(ctx)), snapshot(std::move(snapshot)), lease(std::move(lease)),
          permit(std::move(permit)), batch_permit(std::move(batch_permit)), body(std::move(body)),
          sink(std::move(sink)), try_sink(std::move(try_sink)), done(std::move(done)),
          abort_output(std::move(abort_output))
    {
    }

    bool Dead() const
    {
        return service.stopping_ || ctx->cancelled || !ctx->LeaseAlive() || !ctx->client_alive();
    }
    void Finish(int status, const std::string &error) noexcept
    {
        try
        {
            service.Finalize(ctx, lease, status, error);
        }
        catch (...)
        {
        }
        permit.reset();
        batch_permit.reset();
        try
        {
            done();
        }
        catch (...)
        {
        }
    }
    void Cancel(const char *code = "REQUEST_CANCELLED") noexcept
    {
        ctx->cancelled = true;
        try
        {
            abort_output();
        }
        catch (...)
        {
        }
        Finish(499, code);
    }
    void Fail(int status, const std::string &error, const std::string &retry_after = {}) noexcept
    {
        try
        {
            bool accepted = false;
            if (ctx->response_committed)
            {
                // No change to HTTP status or upstream after SSE headers have been accepted.
                auto bytes = Chunk(
                    "event: error\ndata: " +
                    json{{"error", {{"code", error}}}, {"request_id", ctx->request_id}}.dump() + "\n\n");
                bytes += "0\r\n\r\n";
                accepted = sink(bytes);
            }
            else
            {
                auto response = service.Error(status, error, retry_after);
                response.headers.emplace_back("X-Request-Id", ctx->request_id);
                accepted = sink(response.serialize(ctx->keep_alive));
            }
            if (!accepted && status != 504)
            {
                Cancel();
                return;
            }
        }
        catch (...)
        {
            try
            {
                abort_output();
            }
            catch (...)
            {
            }
        }
        Finish(status, error);
    }
    void Start(std::optional<UpstreamConfig> first = {}) noexcept
    {
        try
        {
            if (!first && Dead())
                return Cancel();
            const auto now = std::chrono::steady_clock::now();
            if (!first && now >= ctx->deadline)
                return Fail(504, "UPSTREAM_TIMEOUT");
            if (!first && tried.empty() &&
                now - ctx->start > std::chrono::milliseconds(snapshot->config.queue_timeout_ms))
                return Fail(503, "QUEUE_TIMEOUT");
            auto upstream = first ? first : snapshot->router->Pick(ctx->model, tried);
            if (!upstream)
                return Fail(503, "NO_HEALTHY_UPSTREAM");
            tried.push_back(upstream->name);
            if (!service.StartAttempt(*ctx, *upstream, *lease, first.has_value()))
            {
                snapshot->router->Report(upstream->name, false, upstream->circuit_epoch, true);
                if (Dead())
                    return Cancel();
                if (std::chrono::steady_clock::now() >= ctx->deadline)
                    return Fail(504, "UPSTREAM_TIMEOUT");
                if (first)
                    return Fail(503, "QUEUE_TIMEOUT");
                if (ctx->claim_conflict)
                    return Fail(409, "ATTEMPT_CONFLICT");
                return Fail(503, "USAGE_INTENT_UNAVAILABLE");
            }
            auto self = shared_from_this();
            const auto submitted = std::chrono::steady_clock::now();
            const bool accepted = service.async_streams_->Submit(
                *upstream, upstream->served_model.empty() ? body : UpstreamBody(*upstream, body),
                [self](int, const std::string &)
                {
                    if (self->Dead() || std::chrono::steady_clock::now() >= self->ctx->deadline)
                        return false;
                    auto header = CommitStream(*self->ctx);
                    if (!self->try_sink(header))
                    {
                        // A full shared budget is transient. Retry header and first data as
                        // one atomic write via the regular curl pause/replay path.
                        self->ctx->response_committed = false;
                        self->pending_header = std::move(header);
                    }
                    return true;
                },
                [self](const char *bytes, std::size_t n)
                {
                    using Write = AsyncUpstreamStreams::Write;
                    if (self->Dead() || std::chrono::steady_clock::now() >= self->ctx->deadline)
                        return Write::Abort;
                    const auto begin = std::chrono::steady_clock::now();
                    const auto accepted = self->try_sink(self->pending_header + Chunk(std::string(bytes, n)));
                    if (accepted && !self->pending_header.empty())
                    {
                        self->ctx->response_committed = true;
                        self->pending_header.clear();
                    }
                    self->service.response_enqueue_.Observe(
                        std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count());
                    return accepted ? Write::Accepted : Write::Pause;
                },
                [self, name = upstream->name, epoch = upstream->circuit_epoch, now, submitted](StreamResult result)
                {
                    if (self->ctx->TraceEnabled())
                        self->ctx->Trace("upstream", self->ctx->upstream_attempts, submitted);
                    self->Complete(name, epoch, now, std::move(result));
                }, ctx,
                snapshot->config.response_max_bytes, snapshot->config.slow_client_timeout_ms);
            if (!accepted)
            {
                service.FinishAttempt(*ctx, 0, true, false);
                snapshot->router->Report(upstream->name, false, upstream->circuit_epoch, true);
                Cancel();
            }
        }
        catch (...)
        {
            Fail(500, "INTERNAL_ERROR");
        }
    }
    void Complete(const std::string &upstream, long long epoch, std::chrono::steady_clock::time_point start,
                  StreamResult result) noexcept
    {
        try
        {
            service.FinishAttempt(*ctx, result.status, result.safe_retry, result.ok);
            service.ObserveUpstream(result.timings, start);
            const bool slow = result.error == "SLOW_CLIENT_TIMEOUT";
            const bool dead = Dead();
            const bool late = std::chrono::steady_clock::now() >= ctx->deadline;
            const bool failure =
                (!result.ok || result.status >= 500 || result.status == 429) && !dead && !slow;
            snapshot->router->Report(upstream, failure, epoch, dead || slow || late);
            if (failure)
                ++service.upstream_errors_;
            if (dead || slow)
                return Cancel(slow ? "SLOW_CLIENT_TIMEOUT" : "REQUEST_CANCELLED");
            if (late)
                return Fail(504, "UPSTREAM_TIMEOUT");
            if (RetryAttempt(*ctx, snapshot->config, tried.size(), result.safe_retry, result.status,
                             result.retry_after))
            {
                // An intent INSERT can block. Never run it on the sole curl completion worker.
                auto self = shared_from_this();
                Task retry;
                retry.deadline = ctx->deadline;
                retry.onExpire_ = [self] { self->Fail(504, "UPSTREAM_TIMEOUT"); };
                retry.run_ = [self] { self->Start(); };
                if (service.stream_pool_.submit(std::move(retry)) != TaskQueue::PushResult::Success)
                    return Fail(503, "STREAM_QUEUE_FULL");
                return;
            }
            if (result.ok)
            {
                if (!sink("0\r\n\r\n"))
                    return Cancel();
                return Finish(200, "");
            }
            if (ctx->response_committed || result.status < 400)
                return Fail(result.error == "UPSTREAM_TIMEOUT" ? 504 : 502,
                            result.error.empty() ? "UPSTREAM_FAILED" : result.error);
            Fail(result.status, "UPSTREAM_HTTP_" + std::to_string(result.status), result.retry_after);
        }
        catch (...)
        {
            Fail(500, "INTERNAL_ERROR");
        }
    }
};
void ModelGateService::StartAsyncStream(const std::shared_ptr<RequestContext> &ctx,
                                        const std::shared_ptr<Snapshot> &snapshot,
                                        const std::shared_ptr<Lease> &lease,
                                        std::shared_ptr<AdmissionPermit> permit,
                                        std::shared_ptr<AdmissionPermit> batch_permit, std::string body,
                                        Sink sink, Sink try_sink, std::function<void()> done,
                                        std::function<void()> abort_output, std::optional<UpstreamConfig> first)
{
    auto job = std::make_shared<AsyncStream>(*this, ctx, snapshot, lease, std::move(permit),
                                             std::move(batch_permit), std::move(body), std::move(sink),
                                             std::move(try_sink), std::move(done), std::move(abort_output));
    job->Start(std::move(first));
}

void ModelGateService::Execute(const std::shared_ptr<RequestContext> &ctx, const std::shared_ptr<Snapshot> &s,
                               const std::shared_ptr<Lease> &lease, std::string body, Sink sink,
                               std::function<void()> done, const std::function<void()> &abort_output,
                               std::optional<UpstreamConfig> first)
{
    struct Done
    {
        std::function<void()> f;
        ~Done()
        {
            try
            {
                f();
            }
            catch (...)
            {
            }
        }
    } completion{done};
    const auto original_sink = std::move(sink);
    sink = [this, original_sink](const std::string &bytes)
    {
        const auto begin = std::chrono::steady_clock::now();
        const bool accepted = original_sink(bytes);
        response_enqueue_.Observe(
            std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count());
        return accepted;
    };
    auto fail = [&](int status, const std::string &error)
    {
        if (ctx->response_committed && ctx->stream)
        {
            sink(Chunk("event: error\ndata: " +
                       json{{"error", {{"code", error}}}, {"request_id", ctx->request_id}}.dump() + "\n\n"));
            sink("0\r\n\r\n");
        }
        else if (!ctx->response_committed)
        {
            auto out = Error(status, error);
            out.headers.emplace_back("X-Request-Id", ctx->request_id);
            sink(out.serialize(ctx->keep_alive));
        }
        Finalize(ctx, lease, status, error);
    };
    try
    {
        if (!first && std::chrono::steady_clock::now() - ctx->start >
            std::chrono::milliseconds(s->config.queue_timeout_ms))
        {
            fail(503, "QUEUE_TIMEOUT");
            return;
        }
        std::vector<std::string> tried;
        for (int attempt = 0; attempt < s->config.retry_attempts; ++attempt)
        {
            if (!first && (stopping_ || ctx->cancelled || !ctx->LeaseAlive() || !ctx->client_alive()))
            {
                ctx->cancelled = true;
                fail(499, "REQUEST_CANCELLED");
                return;
            }
            if (!first && std::chrono::steady_clock::now() >= ctx->deadline)
            {
                fail(504, "UPSTREAM_TIMEOUT");
                return;
            }
            const bool persisted = first.has_value();
            auto u = first ? std::exchange(first, {}) : s->router->Pick(ctx->model, tried);
            if (!u)
            {
                fail(503, "NO_HEALTHY_UPSTREAM");
                return;
            }
            tried.push_back(u->name);
            if (!StartAttempt(*ctx, *u, *lease, persisted))
            {
                s->router->Report(u->name, false, u->circuit_epoch, true);
                if ((persisted && stopping_) || ctx->cancelled || !ctx->LeaseAlive() || !ctx->client_alive())
                {
                    ctx->cancelled = true;
                    if (abort_output)
                        abort_output();
                    Finalize(ctx, lease, 499, "REQUEST_CANCELLED");
                }
                else if (std::chrono::steady_clock::now() >= ctx->deadline)
                    fail(504, "UPSTREAM_TIMEOUT");
                else if (persisted)
                    fail(503, "QUEUE_TIMEOUT");
                else if (ctx->claim_conflict)
                    fail(409, "ATTEMPT_CONFLICT");
                else
                    fail(503, "USAGE_INTENT_UNAVAILABLE");
                return;
            }
            const auto start = std::chrono::steady_clock::now();
            UpstreamTimings timing;
            int status = 0;
            bool ok = false, safe = false;
            std::string response, error, retry_after;
            const auto mapped_body = u->served_model.empty() ? std::string{} : UpstreamBody(*u, body);
            const auto &outbound_body = u->served_model.empty() ? body : mapped_body;
            if (ctx->stream)
            {
                auto result = UpstreamClient::Stream(
                    *u, outbound_body,
                    [&](int, const std::string &)
                    {
                        if (!ctx->LeaseAlive() || ctx->cancelled ||
                            std::chrono::steady_clock::now() >= ctx->deadline)
                            return false;
                        return sink(CommitStream(*ctx));
                    },
                    [&](const char *p, size_t n)
                    {
                        if (stopping_)
                            ctx->cancelled = true;
                        return !ctx->cancelled && ctx->LeaseAlive() &&
                               std::chrono::steady_clock::now() < ctx->deadline &&
                               sink(Chunk(std::string(p, n)));
                    },
                    ctx, s->config.response_max_bytes);
                timing = result.timings;
                status = result.status;
                ok = result.ok;
                safe = result.safe_retry;
                response = std::move(result.body);
                error = result.error;
                retry_after = result.retry_after;
            }
            else
            {
                auto result = UpstreamClient::Complete(*u, outbound_body, ctx, s->config.response_max_bytes);
                timing = result.timings;
                status = result.status;
                ok = result.transport_ok;
                safe = result.safe_retry;
                response = std::move(result.body);
                error = result.error;
                retry_after = result.retry_after;
            }
            if (ctx->TraceEnabled())
                ctx->Trace("upstream", ctx->upstream_attempts, start);
            ObserveUpstream(timing, start);
            FinishAttempt(*ctx, status, safe, ok);
            const bool failure =
                (!ok || status >= 500 || status == 429) && !ctx->cancelled && ctx->client_alive();
            s->router->Report(u->name, failure, u->circuit_epoch,
                              ctx->cancelled || !ctx->LeaseAlive() || !ctx->client_alive() ||
                                  std::chrono::steady_clock::now() >= ctx->deadline);
            if (failure)
                ++upstream_errors_;
            if (ctx->cancelled || !ctx->LeaseAlive() || !ctx->client_alive())
            {
                ctx->cancelled = true;
                if (abort_output)
                    abort_output();
                Finalize(ctx, lease, 499, "REQUEST_CANCELLED");
                return;
            }
            if (std::chrono::steady_clock::now() >= ctx->deadline)
            {
                fail(504, "UPSTREAM_TIMEOUT");
                return;
            }
            if (RetryAttempt(*ctx, s->config, tried.size(), safe, status, retry_after))
                continue;
            if (!ok && (ctx->response_committed || status < 300))
            {
                fail(error == "UPSTREAM_TIMEOUT" ? 504 : 502, error.empty() ? "UPSTREAM_FAILED" : error);
                return;
            }
            if (ctx->stream && ok)
            {
                if (!sink("0\r\n\r\n"))
                    ctx->cancelled = true;
                Finalize(ctx, lease, ctx->cancelled ? 499 : 200, ctx->cancelled ? "REQUEST_CANCELLED" : "");
                return;
            }
            HttpResponse out;
            const auto code = status >= 400 ? "UPSTREAM_HTTP_" + std::to_string(status) : "";
            // Upstream errors are normalized; never reflect provider credentials or debug details.
            if (!code.empty())
                out = Error(status, code, retry_after);
            else
            {
                out.status = status;
                out.body = std::move(response);
                out.headers.emplace_back("X-ModelGate-Upstream", u->name);
                out.headers.emplace_back("X-ModelGate-Tried", std::to_string(tried.size()));
                if (!retry_after.empty())
                    out.headers.emplace_back("Retry-After", retry_after);
            }
            out.headers.emplace_back("X-Request-Id", ctx->request_id);
            ctx->response_committed = true;
            if (!sink(out.serialize(ctx->keep_alive)))
                ctx->cancelled = true;
            Finalize(ctx, lease, ctx->cancelled ? 499 : status, ctx->cancelled ? "REQUEST_CANCELLED" : code);
            return;
        }
        fail(502, "UPSTREAM_FAILED");
    }
    catch (...)
    {
        fail(500, "INTERNAL_ERROR");
    }
}
} // namespace modelgate
