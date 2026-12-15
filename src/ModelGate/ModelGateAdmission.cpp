#include "ConsoleAssets.h"
#include "ModelGateService.h"

#include <algorithm>

namespace modelgate
{
using json = nlohmann::json;

namespace
{
bool ModelEnabled(const ModelGateConfig &c, const std::string &model)
{
    for (const auto &m : c.models)
        if (m.at("name") == model)
            return m.value("enabled", true);
    return true;
}
} // namespace

class ModelGateService::AdmissionPermit
{
  public:
    AdmissionPermit(std::atomic<int> &used, int limit) : used_(used)
    {
        auto count = used_.load(std::memory_order_relaxed);
        while (count < limit)
        {
            if (used_.compare_exchange_weak(count, count + 1, std::memory_order_relaxed))
            {
                held_ = true;
                return;
            }
        }
    }
    ~AdmissionPermit()
    {
        if (held_)
            used_.fetch_sub(1, std::memory_order_relaxed);
    }
    AdmissionPermit(const AdmissionPermit &) = delete;
    AdmissionPermit &operator=(const AdmissionPermit &) = delete;
    bool Held() const
    {
        return held_;
    }

  private:
    std::atomic<int> &used_;
    bool held_ = false;
};

void ModelGateService::Process(const HttpRequest &r, Sink sink, std::function<void()> done,
                               std::function<bool()> alive, Sink try_sink, std::function<void()> abort_output)
{
    const auto s = SnapshotNow();
    const auto path = r.path.substr(0, r.path.find('?'));
    auto send = [&](HttpResponse out)
    {
        sink(out.serialize(r.keep_alive, r.method == "HEAD"));
        done();
    };
    if (path.rfind("/admin/", 0) == 0)
    {
        send(Admin(r, s));
        return;
    }
    if (r.method == "GET" &&
        (path == "/console" || path == "/console/style.css" || path == "/console/app.js"))
    {
        HttpResponse out;
        if (path == "/console")
        {
            out.content_type = "text/html; charset=utf-8";
            out.body = console::Index;
        }
        else if (path == "/console/style.css")
        {
            out.content_type = "text/css; charset=utf-8";
            out.body = console::Style;
        }
        else
        {
            out.content_type = "text/javascript; charset=utf-8";
            out.body = console::Script;
        }
        out.headers = {{"Cache-Control", "no-store"},
                       {"X-Content-Type-Options", "nosniff"},
                       {"Content-Security-Policy", "default-src 'self'; object-src 'none'; base-uri 'none'; "
                                                   "frame-ancestors 'none'; form-action 'none'"}};
        send(std::move(out));
        return;
    }
    if (path == "/healthz" && r.method == "GET")
    {
        HttpResponse out;
        out.body = json{{"service", "ModelGate"},
                        {"healthy", s->router->HealthyCount()},
                        {"active", active_.load()},
                        {"config_version", s->version}}
                       .dump();
        send(out);
        return;
    }
    if (path == "/metrics")
    {
        if (r.method != "GET")
        {
            send(Error(405, "METHOD_NOT_ALLOWED"));
            return;
        }
        if (s->config.auth_enabled && !SecureEqual(Bearer(r), Env(s->config.admin_key_env)))
        {
            send(Error(401, "ADMIN_AUTH_REQUIRED"));
            return;
        }
        HttpResponse out;
        out.content_type = "text/plain; version=0.0.4";
        out.body = MetricsText();
        send(out);
        return;
    }
    if (path == "/v1/models")
    {
        if (r.method != "GET")
        {
            send(Error(405, "METHOD_NOT_ALLOWED"));
            return;
        }
        json agent;
        bool source_limited = false;
        if (!Authenticate(r, s, agent, &source_limited))
        {
            send(Error(source_limited ? 429 : 401, source_limited ? "AUTH_SOURCE_LIMIT" : "INVALID_API_KEY"));
            return;
        }
        auto data = json::array();
        for (const auto &m : s->router->Models())
            if (ModelEnabled(s->config, m) &&
                (!s->config.auth_enabled ||
                 std::find(agent["models"].begin(), agent["models"].end(), json(m)) != agent["models"].end()))
                data.push_back({{"id", m}, {"object", "model"}, {"owned_by", "ModelGate"}});
        HttpResponse out;
        out.body = json{{"object", "list"}, {"data", data}}.dump();
        send(out);
        return;
    }
    if (path != "/v1/chat/completions")
    {
        send(Error(404, "NOT_FOUND"));
        return;
    }
    if (r.method != "POST")
    {
        send(Error(405, "METHOD_NOT_ALLOWED"));
        return;
    }
    auto ctx = std::make_shared<RequestContext>();
    ctx->start = r.received_at;
    ctx->keep_alive = r.keep_alive;
    ctx->deadline = ctx->start + std::chrono::milliseconds(s->config.request_timeout_ms);
    ctx->client_alive = [this, alive] { return !stopping_ && alive(); };
    ++requests_;
    queue_wait_.Observe(std::chrono::duration<double>(std::chrono::steady_clock::now() - ctx->start).count());
    auto reject = [&](int status, const std::string &code)
    {
        Finalize(ctx, nullptr, status, code);
        auto out = Error(status, code);
        out.headers.emplace_back("X-Request-Id", ctx->request_id);
        send(out);
    };
    if (stopping_)
    {
        reject(503, "SERVICE_SHUTTING_DOWN");
        return;
    }
    if (std::chrono::steady_clock::now() - ctx->start > std::chrono::milliseconds(s->config.queue_timeout_ms))
    {
        reject(503, "QUEUE_TIMEOUT");
        return;
    }
    if (r.body.size() > s->config.request_max_bytes)
    {
        reject(413, "REQUEST_TOO_LARGE");
        return;
    }
    json body;
    try
    {
        body = json::parse(r.body);
    }
    catch (...)
    {
        reject(400, "BAD_JSON");
        return;
    }
    if (!body.is_object() || !body.contains("model") || !body["model"].is_string() ||
        body["model"].get<std::string>().empty())
    {
        reject(400, "MISSING_MODEL");
        return;
    }
    if (body["model"].get<std::string>().size() > 128)
    {
        reject(400, "INVALID_MODEL");
        return;
    }
    ctx->model = body["model"];
    if (!body.contains("messages") || !body["messages"].is_array())
    {
        reject(400, "INVALID_MESSAGES");
        return;
    }
    for (const auto &m : body["messages"])
    {
        if (!m.is_object() || !m.contains("role") || !m["role"].is_string() ||
            (!m.contains("content") && !m.contains("tool_calls")))
        {
            reject(400, "INVALID_MESSAGES");
            return;
        }
        if (m.contains("content") && !m["content"].is_string() && !m["content"].is_array() &&
            !m["content"].is_null())
        {
            reject(400, "INVALID_MESSAGES");
            return;
        }
    }
    if (body.contains("stream") && !body["stream"].is_boolean())
    {
        reject(400, "INVALID_STREAM");
        return;
    }
    ctx->stream = body.value("stream", false);
    for (auto k : {"max_tokens", "max_completion_tokens"})
        if (body.contains(k) && (!body[k].is_number_integer() || body[k].get<long long>() < 1 ||
                                 body[k].get<long long>() > 1000000000))
        {
            reject(400, "INVALID_TOKEN_LIMIT");
            return;
        }
    for (auto field : {"temperature", "top_p"})
        if (body.contains(field) &&
            (!body[field].is_number() || body[field].get<double>() < 0 ||
             body[field].get<double>() > (std::string(field) == "temperature" ? 2 : 1)))
        {
            reject(400, "INVALID_SAMPLING_PARAMETER");
            return;
        }
    if (body.contains("n") &&
        (!body["n"].is_number_integer() || body["n"].get<long long>() < 1 || body["n"].get<long long>() > 16))
    {
        reject(400, "INVALID_N");
        return;
    }
    if (body.contains("tools") && !body["tools"].is_array())
    {
        reject(400, "INVALID_TOOLS");
        return;
    }
    json agent;
    bool source_limited = false;
    if (!Authenticate(r, s, agent, &source_limited))
    {
        reject(source_limited ? 429 : 401, source_limited ? "AUTH_SOURCE_LIMIT" : "INVALID_API_KEY");
        return;
    }
    ctx->agent_id = agent.at("agent_id");
    ctx->batch = agent.value("traffic_class", std::string("online")) == "batch";
    if (s->config.auth_enabled &&
        std::find(agent["models"].begin(), agent["models"].end(), json(ctx->model)) == agent["models"].end())
    {
        reject(403, "MODEL_FORBIDDEN");
        return;
    }
    if (!ModelEnabled(s->config, ctx->model) || !s->router->HasModel(ctx->model))
    {
        reject(404, "MODEL_NOT_FOUND");
        return;
    }
    Limits al = ReadLimits(agent.value("limits", json::object()), s->config.agent_defaults), ml;
    if (agent.contains("model_limits") && agent["model_limits"].contains(ctx->model))
        ml = ReadLimits(agent["model_limits"][ctx->model]);
    long long budget = 0;
    if (body.contains("modelgate_token_budget"))
    {
        if (!body["modelgate_token_budget"].is_number_integer() ||
            body["modelgate_token_budget"].get<long long>() < 1 ||
            body["modelgate_token_budget"].get<long long>() > 1000000000)
        {
            reject(400, "INVALID_TOKEN_BUDGET");
            return;
        }
        budget = body["modelgate_token_budget"].get<long long>();
        body.erase("modelgate_token_budget");
    }
    if ((s->config.tpm_limit > 0 || al.tpm > 0 || ml.tpm > 0) && budget == 0)
    {
        reject(400, "TOKEN_BUDGET_REQUIRED");
        return;
    }
    if (budget > 0 &&
        ((body.contains("max_tokens") && body["max_tokens"].get<long long>() > budget) ||
         (body.contains("max_completion_tokens") && body["max_completion_tokens"].get<long long>() > budget)))
    {
        reject(400, "INVALID_TOKEN_BUDGET");
        return;
    }
    if (ctx->stream && body.contains("stream_options") && !body["stream_options"].is_object())
    {
        reject(400, "INVALID_STREAM_OPTIONS");
        return;
    }
    for (const auto &policy : s->config.models)
        if (policy.at("name") == ctx->model)
        {
            if (policy.contains("max_completion_tokens"))
            {
                auto cap = policy.at("max_completion_tokens").get<long long>();
                if ((body.contains("max_tokens") && body["max_tokens"].get<long long>() > cap) ||
                    (body.contains("max_completion_tokens") &&
                     body["max_completion_tokens"].get<long long>() > cap))
                {
                    reject(400, "MODEL_OUTPUT_LIMIT");
                    return;
                }
                if (!body.contains("max_tokens") && !body.contains("max_completion_tokens"))
                    body["max_completion_tokens"] = budget > 0 ? std::min(cap, budget) : cap;
            }
            if (policy.contains("context_tokens"))
            {
                auto context = policy.at("context_tokens").get<long long>();
                if ((budget > 0 && budget > context) ||
                    (body.contains("max_tokens") && body["max_tokens"].get<long long>() > context) ||
                    (body.contains("max_completion_tokens") &&
                     body["max_completion_tokens"].get<long long>() > context))
                {
                    reject(400, "MODEL_CONTEXT_BUDGET_LIMIT");
                    return;
                }
            }
        }
    if (budget > 0)
    {
        auto output = body.contains("max_completion_tokens") ? body["max_completion_tokens"].get<long long>()
                                                             : body.value("max_tokens", 0LL);
        if (output * body.value("n", 1LL) > budget)
        {
            reject(400, "INVALID_TOKEN_BUDGET");
            return;
        }
    }
    std::shared_ptr<AdmissionPermit> stream_permit, batch_permit;
    if (ctx->batch)
    {
        batch_permit =
            std::make_shared<AdmissionPermit>(batch_admission_inflight_, s->config.batch_admission_limit);
        if (!batch_permit->Held())
        {
            ++batch_admission_rejected_;
            reject(503, "BATCH_ADMISSION_LIMIT");
            return;
        }
    }
    if (ctx->stream && s->config.stream_admission_limit != 0)
    {
        // Bound waiting plus executing streams before any shared lease is acquired.
        stream_permit =
            std::make_shared<AdmissionPermit>(stream_admission_inflight_, s->config.stream_admission_limit);
        if (!stream_permit->Held())
        {
            ++stream_admission_rejected_;
            reject(503, "STREAM_ADMISSION_LIMIT");
            return;
        }
    }
    std::shared_ptr<Lease> lease;
    std::string error;
    const auto acquire_start = std::chrono::steady_clock::now();
    const bool acquired =
        traffic_.Acquire(ctx, al, ml, budget, lease, error,
                         Limits{s->config.rpm_limit, s->config.tpm_limit, s->config.max_concurrency});
    quota_acquire_.Observe(
        std::chrono::duration<double>(std::chrono::steady_clock::now() - acquire_start).count());
    if (!acquired)
    {
        stream_permit.reset();
        batch_permit.reset();
        if (error == "BATCH_SHARED_LIMIT" || error == "BATCH_TPM_LIMIT")
            ++batch_shared_rejected_;
        reject(error == "REDIS_DEADLINE"                                         ? 504
               : (error.rfind("REDIS_", 0) == 0 || error == "QUOTA_STATE_ERROR") ? 503
                                                                                 : 429,
               error);
        return;
    }
    ++active_;
    if (ctx->stream)
    {
        ++streams_;
        ++stream_active_;
        body["stream_options"]["include_usage"] = true;
    }
    if (ctx->stream || ctx->batch)
    {
        if (ctx->stream && async_streams_ && try_sink && abort_output)
        {
            StartAsyncStream(ctx, s, lease, std::move(stream_permit), std::move(batch_permit), body.dump(),
                             std::move(sink), std::move(try_sink), std::move(done), std::move(abort_output));
            return;
        }
        Task task;
        task.enqueued = ctx->start;
        task.deadline =
            std::min(ctx->deadline, ctx->start + std::chrono::milliseconds(s->config.queue_timeout_ms));
        task.onExpire_ = [this, ctx, lease, sink, done]
        {
            try
            {
                auto out = Error(503, "QUEUE_TIMEOUT");
                out.headers.emplace_back("X-Request-Id", ctx->request_id);
                sink(out.serialize(ctx->keep_alive));
                done();
            }
            catch (...)
            {
            }
            Finalize(ctx, lease, 503, "QUEUE_TIMEOUT");
        };
        task.run_ = [this, ctx, s, lease, body = body.dump(), sink, done, abort_output]
        { Execute(ctx, s, lease, body, sink, done, abort_output); };
        auto &pool = ctx->stream ? stream_pool_ : *batch_pool_;
        // Keep local permits alive even if submission rejects and destroys its copy of Task.
        if (stream_permit || batch_permit)
            task.onComplete_ = [stream_permit, batch_permit] {};
        if (pool.submit(std::move(task)) != TaskQueue::PushResult::Success)
        {
            const auto *code = ctx->stream ? "STREAM_QUEUE_FULL" : "BATCH_QUEUE_FULL";
            Finalize(ctx, lease, 503, code);
            auto out = Error(503, code);
            out.headers.emplace_back("X-Request-Id", ctx->request_id);
            send(out);
        }
    }
    else
        Execute(ctx, s, lease, body.dump(), std::move(sink), std::move(done), abort_output);
}
} // namespace modelgate
