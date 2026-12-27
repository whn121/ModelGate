#include "UpstreamClient.h"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <curl/curl.h>
#include <list>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <unordered_map>
namespace modelgate
{
namespace
{
template <typename Number>
bool ParseMetricToken(const std::string &token, Number &value)
{
    const char *begin = token.data();
    const char *end = begin + token.size();
    if (begin != end && *begin == '+')
    {
        ++begin;
        if (begin != end && *begin == '-')
            return false;
    }
    const auto parsed = std::from_chars(begin, end, value);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}

void Init()
{
    static std::once_flag once;
    static CURLcode rc;
    std::call_once(once, [] { rc = curl_global_init(CURL_GLOBAL_DEFAULT); });
    if (rc != CURLE_OK)
        throw std::runtime_error("CURL_INIT_FAILED");
}
struct Transfer
{
    CURL *curl = nullptr;
    curl_slist *headers = nullptr;
    std::shared_ptr<RequestContext> request;
    UpstreamClient::HeaderSink header_sink;
    UpstreamClient::DataSink data_sink;
    AsyncUpstreamStreams::BodySink async_sink;
    bool replay_body = false;
    std::chrono::steady_clock::time_point pause_since{};
    std::atomic<long> *pauses = nullptr;
    bool stream = false, committed = false, too_large = false, done = false, callback_failed = false,
         type_seen = false;
    int status = 0;
    std::size_t max_bytes = 8 * 1024 * 1024, header_bytes = 0;
    std::string body, type, retry_after, line, event_data;
    bool has_data = false;
    std::chrono::steady_clock::time_point started;
    double first_body = 0;
    bool saw_content = false;
    ~Transfer()
    {
        if (curl)
            curl_easy_cleanup(curl);
        if (headers)
            curl_slist_free_all(headers);
    }
};
bool Cancelled(Transfer *t)
{
    if (!t->request)
        return false;
    if (t->request->cancelled || !t->request->LeaseAlive() ||
        (t->request->client_alive && !t->request->client_alive()))
    {
        t->request->cancelled = true;
        return true;
    }
    return std::chrono::steady_clock::now() >= t->request->deadline;
}
int Progress(void *p, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
{
    try
    {
        return Cancelled(static_cast<Transfer *>(p)) ? 1 : 0;
    }
    catch (...)
    {
        return 1;
    }
}
std::string Lower(std::string s)
{
    for (auto &c : s)
        c = std::tolower(static_cast<unsigned char>(c));
    return s;
}
std::string Trim(std::string s)
{
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t'))
        s.pop_back();
    size_t i = s.find_first_not_of(" \t");
    return i == std::string::npos ? "" : s.substr(i);
}
void Usage(Transfer *t, const std::string &text)
{
    if (!t->request)
        return;
    try
    {
        auto j = nlohmann::json::parse(text);
        // Reuse the existing complete event/body parse, including for usage-free deltas.
        if (t->request->TraceEnabled() && !t->saw_content && j.contains("choices") && j["choices"].is_array())
        {
            const char *key = t->stream ? "delta" : "message";
            for (const auto &choice : j["choices"])
            {
                if (choice.contains(key) && choice[key].contains("content"))
                {
                    const auto &value = choice[key]["content"];
                    if (value.is_string() && !value.get_ref<const std::string &>().empty())
                    {
                        t->saw_content = true;
                        t->request->Trace("first_content", t->request->upstream_attempts, t->started);
                        break;
                    }
                }
            }
        }
        if (!j.is_object() || !j.contains("usage") || !j["usage"].is_object())
            return;
        const auto &u = j["usage"];
        for (auto k : {"prompt_tokens", "completion_tokens", "total_tokens"})
            if (!u.contains(k) || !u[k].is_number_integer() || u[k].get<long long>() < 0 ||
                u[k].get<long long>() > 1000000000LL)
                return;
        if (u["total_tokens"].get<long long>() !=
            u["prompt_tokens"].get<long long>() + u["completion_tokens"].get<long long>())
            return;
        t->request->usage = {{"prompt_tokens", u["prompt_tokens"]},
                             {"completion_tokens", u["completion_tokens"]},
                             {"total_tokens", u["total_tokens"]}};
    }
    catch (...)
    {
    }
}
void Event(Transfer *t)
{
    if (!t->has_data)
        return;
    if (t->event_data == "[DONE]")
        t->done = true;
    else
        Usage(t, t->event_data);
    t->event_data.clear();
    t->has_data = false;
}
bool Line(Transfer *t)
{
    auto &line = t->line;
    if (!line.empty() && line.back() == '\r')
        line.pop_back();
    if (line.empty())
        Event(t);
    else if (line == "data" || line.rfind("data:", 0) == 0)
    {
        std::size_t at = line == "data" ? line.size() : 5;
        if (at < line.size() && line[at] == ' ')
            ++at;
        const auto size = line.size() - at;
        if (size + (t->has_data ? 1 : 0) > 65536 - t->event_data.size())
        {
            t->too_large = true;
            return false;
        }
        if (t->has_data)
            t->event_data += '\n';
        t->event_data.append(line, at, size);
        t->has_data = true;
    }
    line.clear();
    return true;
}
std::size_t Header(char *p, size_t size, size_t count, void *user)
{
    auto *t = static_cast<Transfer *>(user);
    const size_t n = size * count;
    try
    {
        if (n > 65536 - t->header_bytes)
            return 0;
        t->header_bytes += n;
        std::string s(p, n);
        if (s.rfind("HTTP/", 0) == 0)
        {
            auto at = s.find(' ');
            if (at != std::string::npos)
                t->status = std::atoi(s.c_str() + at + 1);
            t->type.clear();
            t->type_seen = false;
            t->retry_after.clear();
        }
        else if (s == "\r\n" || s == "\n")
        {
            if (t->stream && t->status >= 200 && t->status < 300 && !t->committed)
            {
                if (Lower(Trim(t->type.substr(0, t->type.find(';')))) != "text/event-stream")
                {
                    t->callback_failed = true;
                    return 0;
                }
                t->committed = true;
                if (!t->header_sink(t->status, t->type))
                    return 0;
            }
        }
        else
        {
            auto at = s.find(':');
            if (at != std::string::npos)
            {
                auto name = Lower(s.substr(0, at));
                auto v = Trim(s.substr(at + 1));
                if (name == "content-type")
                {
                    // Conflicting singleton media types are ambiguous; reject before commit.
                    if (t->type_seen && Lower(t->type) != Lower(v))
                    {
                        t->callback_failed = true;
                        return 0;
                    }
                    t->type_seen = true;
                    t->type = v;
                }
                else if (name == "retry-after" && !v.empty() && v.size() <= 64 &&
                         v.find_first_of("\r\n") == std::string::npos &&
                         (v.find_first_not_of("0123456789") == std::string::npos ||
                          curl_getdate(v.c_str(), nullptr) >= 0))
                    t->retry_after = v;
            }
        }
        return n;
    }
    catch (...)
    {
        t->callback_failed = true;
        return 0;
    }
}
std::size_t Body(char *p, size_t size, size_t count, void *user)
{
    auto *t = static_cast<Transfer *>(user);
    const size_t n = size * count;
    try
    {
        if (Cancelled(t))
            return 0;
        if (n && t->first_body == 0)
            t->first_body =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - t->started).count();
        if (t->stream && t->committed)
        {
            // Bounded data-event observation for usage/DONE; forward original bytes unchanged.
            const char *cursor = p;
            const char *end = p + n;
            while (!t->replay_body && cursor != end)
            {
                const auto *newline = static_cast<const char *>(std::memchr(cursor, '\n', end - cursor));
                const auto length = static_cast<std::size_t>((newline ? newline : end) - cursor);
                if (length > 65536 - t->line.size())
                {
                    t->too_large = true;
                    return 0;
                }
                t->line.append(cursor, length);
                if (!newline)
                    break;
                if (!Line(t))
                    return 0;
                cursor = newline + 1;
            }
            if (t->async_sink)
            {
                switch (t->async_sink(p, n))
                {
                case AsyncUpstreamStreams::Write::Pause:
                    // libcurl replays this write on resume. Never parse events/usage twice.
                    if (!t->replay_body)
                    {
                        t->pause_since = std::chrono::steady_clock::now();
                        ++*t->pauses;
                    }
                    t->replay_body = true;
                    return CURL_WRITEFUNC_PAUSE;
                case AsyncUpstreamStreams::Write::Abort:
                    return 0;
                case AsyncUpstreamStreams::Write::Accepted:
                    t->replay_body = false;
                    break;
                }
            }
            else if (!t->data_sink(p, n))
                return 0;
            return n;
        }
        if (n > t->max_bytes - t->body.size())
        {
            t->too_large = true;
            return 0;
        }
        t->body.append(p, n);
        return n;
    }
    catch (...)
    {
        t->callback_failed = true;
        return 0;
    }
}
bool Setup(Transfer &t, const UpstreamConfig &u, const std::string &suffix, const std::string *body)
{
    Init();
    t.curl = curl_easy_init();
    if (!t.curl)
        return false;
    auto add = [&](const std::string &h)
    {
        auto *v = curl_slist_append(t.headers, h.c_str());
        if (!v)
            throw std::bad_alloc();
        t.headers = v;
    };
    add("Content-Type: application/json");
    add("Expect:");
    if (t.request && (t.request->client_claimed || !t.request->task_id.empty()))
    {
        add("X-ModelGate-Request-Id: " + t.request->request_id);
        add("X-ModelGate-Attempt-No: " + std::to_string(t.request->upstream_attempts));
    }
    if (!u.api_key_env.empty())
    {
        auto k = Env(u.api_key_env);
        if (k.empty() || k.find_first_of("\r\n") != std::string::npos)
            return false;
        add("Authorization: Bearer " + k);
    }
    std::string url = u.base_url;
    while (!url.empty() && url.back() == '/')
        url.pop_back();
    url += suffix;
    auto *c = t.curl;
    // Avoid implicit retries on stale reused sockets or multiplexed HTTP/2 streams.
    if (t.request && t.request->client_claimed &&
        (curl_easy_setopt(c, CURLOPT_FRESH_CONNECT, 1L) != CURLE_OK ||
         curl_easy_setopt(c, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1) != CURLE_OK))
        return false;
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, t.headers);
    curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT_MS, 3000L);
    long timeout = u.timeout_ms;
    if (t.request)
    {
        auto left = std::chrono::duration_cast<std::chrono::milliseconds>(t.request->deadline -
                                                                          std::chrono::steady_clock::now())
                        .count();
        timeout = std::max<long>(1, std::min<long>(timeout, left));
    }
    curl_easy_setopt(c, CURLOPT_TIMEOUT_MS, timeout);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 15L);
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, Header);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, &t);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, Body);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &t);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, Progress);
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, &t);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    if (body)
    {
        curl_easy_setopt(c, CURLOPT_POST, 1L);
        curl_easy_setopt(c, CURLOPT_POSTFIELDS, body->data());
        curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body->size()));
    }
    return true;
}
std::string Error(Transfer &t, CURLcode c)
{
    if (t.request && t.request->cancelled)
        return "REQUEST_CANCELLED";
    if (c == CURLE_OPERATION_TIMEDOUT ||
        (t.request && std::chrono::steady_clock::now() >= t.request->deadline))
        return "UPSTREAM_TIMEOUT";
    if (t.too_large)
        return "UPSTREAM_RESPONSE_TOO_LARGE";
    if (t.callback_failed)
        return "UPSTREAM_PROTOCOL_ERROR";
    return t.committed ? "STREAM_ABORTED_AFTER_BYTES" : "UPSTREAM_CONNECT_ERROR";
}
UpstreamTimings Timings(Transfer &t)
{
    UpstreamTimings result;
    curl_easy_getinfo(t.curl, CURLINFO_CONNECT_TIME, &result.connect);
    curl_easy_getinfo(t.curl, CURLINFO_STARTTRANSFER_TIME, &result.first_byte);
    curl_easy_getinfo(t.curl, CURLINFO_TOTAL_TIME, &result.total);
    result.first_body = t.first_body;
    return result;
}
bool Safe(CURLcode c)
{
    return c == CURLE_COULDNT_CONNECT || c == CURLE_COULDNT_RESOLVE_HOST || c == CURLE_COULDNT_RESOLVE_PROXY;
}
StreamResult FinishStream(Transfer &t, CURLcode rc)
{
    StreamResult r;
    r.timings = Timings(t);
    r.status = t.status;
    r.body = std::move(t.body);
    r.retry_after = t.retry_after;
    if (rc != CURLE_OK)
    {
        r.error = Error(t, rc);
        r.safe_retry = Safe(rc);
        return r;
    }
    // Provider tolerance: observe a final unterminated data line only after clean HTTP EOF.
    // A curl transport failure must remain a failure even if DONE was seen earlier.
    if (t.committed)
    {
        if (!t.line.empty() && !Line(&t))
        {
            r.error = "UPSTREAM_RESPONSE_TOO_LARGE";
            return r;
        }
        Event(&t);
    }
    r.ok = t.status >= 200 && t.status < 300 && t.committed && t.done;
    if (!r.ok)
        r.error = t.committed ? "STREAM_TRUNCATED" : "UPSTREAM_NON_2XX";
    return r;
}
} // namespace
UpstreamResponse UpstreamClient::Complete(const UpstreamConfig &u, const std::string &body,
                                          const std::shared_ptr<RequestContext> &ctx, size_t max)
{
    UpstreamResponse r;
    Transfer t;
    t.request = ctx;
    t.max_bytes = max;
    try
    {
        if (!Setup(t, u, "/chat/completions", &body))
        {
            r.error = "UPSTREAM_CREDENTIAL_OR_INIT_ERROR";
            return r;
        }
        t.started = std::chrono::steady_clock::now();
        const auto rc = curl_easy_perform(t.curl);
        r.timings = Timings(t);
        r.status = t.status;
        r.retry_after = t.retry_after;
        if (rc != CURLE_OK)
        {
            r.error = Error(t, rc);
            r.safe_retry = Safe(rc);
            return r;
        }
        r.transport_ok = true;
        r.body = std::move(t.body);
        Usage(&t, r.body);
    }
    catch (...)
    {
        r.error = "UPSTREAM_INTERNAL_ERROR";
    }
    return r;
}
bool UpstreamClient::Probe(const UpstreamConfig &u, int ms)
{
    Transfer t;
    auto copy = u;
    copy.timeout_ms = ms;
    try
    {
        return Setup(t, copy, "/models", nullptr) && curl_easy_perform(t.curl) == CURLE_OK &&
               t.status >= 200 && t.status < 300;
    }
    catch (...)
    {
        return false;
    }
}
std::optional<LlamaLoadSample> UpstreamClient::SampleLlamaLoad(const UpstreamConfig &upstream)
{
    auto origin = upstream;
    while (!origin.base_url.empty() && origin.base_url.back() == '/')
        origin.base_url.pop_back();
    const auto scheme = origin.base_url.find("://");
    if (scheme == std::string::npos)
        return std::nullopt;
    const auto path = origin.base_url.find('/', scheme + 3);
    if (path != std::string::npos)
    {
        if (origin.base_url.substr(path) != "/v1")
            return std::nullopt;
        origin.base_url.resize(path);
    }
    origin.timeout_ms = 200;
    auto get = [&](const char *endpoint) -> std::optional<std::string>
    {
        Transfer transfer;
        transfer.max_bytes = 128 * 1024;
        if (!Setup(transfer, origin, endpoint, nullptr) || curl_easy_perform(transfer.curl) != CURLE_OK ||
            transfer.status != 200)
            return std::nullopt;
        return std::move(transfer.body);
    };
    try
    {
        LlamaLoadSample sample;
        sample.sampled_at = std::chrono::steady_clock::now();
        const auto metrics = get("/metrics");
        if (!metrics)
            return std::nullopt;
        std::optional<unsigned> deferred, processing;
        std::istringstream lines(*metrics);
        std::string line;
        while (std::getline(lines, line))
        {
            std::istringstream fields(line);
            std::string name;
            fields >> name;
            // Optional explicit ratio only. Never treat a sequence high-water mark as KV occupancy.
            if (name == "llamacpp:kv_cache_usage_ratio")
            {
                std::string token;
                double value = 0;
                std::int64_t stamp = 0;
                if (sample.kv_fraction || !(fields >> token) || !ParseMetricToken(token, value) ||
                    !std::isfinite(value) || value < 0 || value > 1 ||
                    (fields >> token && (!ParseMetricToken(token, stamp) || fields >> token)))
                    return std::nullopt;
                sample.kv_fraction = value;
                continue;
            }
            if (name != "llamacpp:requests_deferred" && name != "llamacpp:requests_processing")
                continue;
            auto &count = name == "llamacpp:requests_deferred" ? deferred : processing;
            std::string token;
            double value = 0;
            if (count || !(fields >> token) || !ParseMetricToken(token, value) || !std::isfinite(value) ||
                value < 0 || value > 1000000 || std::floor(value) != value)
                return std::nullopt;
            // Prometheus text permits one optional signed millisecond timestamp.
            std::int64_t timestamp = 0;
            if (fields >> token && (!ParseMetricToken(token, timestamp) || fields >> token))
                return std::nullopt;
            count = static_cast<unsigned>(value);
        }
        if (!deferred || !processing)
            return std::nullopt;

        const auto slots_body = get("/slots");
        if (!slots_body)
            return std::nullopt;
        const auto slots = nlohmann::json::parse(*slots_body);
        if (!slots.is_array() || slots.empty() || slots.size() > 1024 || *processing > slots.size())
            return std::nullopt;
        double capacity = 0, occupied = 0;
        for (const auto &slot : slots)
        {
            const auto &context = slot.at("n_ctx");
            const bool active = slot.at("is_processing").get<bool>();
            if (!context.is_number_integer() || context <= 0 || context > 1000000000)
                return std::nullopt;
            const auto limit = context.get<double>();
            capacity += limit;
            // Idle slots can retain an evictable prefix. Exclude it from active pressure.
            if (active)
            {
                const auto &tokens = slot.at("n_prompt_tokens");
                if (!tokens.is_number_integer() || tokens < 0 || tokens > context)
                    return std::nullopt;
                occupied += tokens.get<double>();
            }
        }
        sample.deferred = *deferred;
        sample.processing = *processing;
        sample.slots = static_cast<unsigned>(slots.size());
        sample.context_fraction = occupied / capacity;
        return sample;
    }
    catch (...)
    {
        return std::nullopt;
    }
}
StreamResult UpstreamClient::Stream(const UpstreamConfig &u, const std::string &body,
                                    const HeaderSink &headers, const DataSink &data,
                                    const std::shared_ptr<RequestContext> &ctx, size_t max)
{
    StreamResult r;
    Transfer t;
    t.request = ctx;
    t.max_bytes = max;
    t.stream = true;
    t.header_sink = headers;
    t.data_sink = data;
    try
    {
        if (!Setup(t, u, "/chat/completions", &body))
        {
            r.error = "UPSTREAM_CREDENTIAL_OR_INIT_ERROR";
            return r;
        }
        t.started = std::chrono::steady_clock::now();
        const auto rc = curl_easy_perform(t.curl);
        return FinishStream(t, rc);
    }
    catch (...)
    {
        r.error = "UPSTREAM_INTERNAL_ERROR";
    }
    return r;
}
struct AsyncUpstreamStreams::Impl
{
    using Clock = std::chrono::steady_clock;
    struct Job
    {
        Transfer transfer;
        UpstreamConfig upstream;
        std::string body;
        Completion complete;
        StreamResult result;
        int pause_timeout_ms = 0;
        Clock::time_point next_resume{};
    };
    // Moving list nodes between reactor and finisher does not allocate on cleanup.
    using Jobs = std::list<std::unique_ptr<Job>>;
    std::mutex mutex;
    std::condition_variable incoming_cv, completed_cv;
    Jobs incoming, completed;
    std::atomic<bool> closing{false};
    bool reactor_done = false;
    std::atomic<long> active{0}, pauses{0};
    CURLM *multi = nullptr;
    std::thread reactor, finisher;

    Impl()
    {
        Init();
        if (!(curl_version_info(CURLVERSION_NOW)->features & CURL_VERSION_ASYNCHDNS))
            throw std::runtime_error("STREAM_ASYNC_REQUIRES_ASYNC_DNS");
        multi = curl_multi_init();
        if (!multi)
            throw std::runtime_error("CURL_MULTI_INIT_FAILED");
        try
        {
            finisher = std::thread([this] { Finish(); });
            reactor = std::thread([this] { Run(); });
        }
        catch (...)
        {
            Stop();
            curl_multi_cleanup(multi);
            throw;
        }
    }
    ~Impl()
    {
        Stop();
        curl_multi_cleanup(multi);
    }
    void Stop()
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            closing = true;
        }
        incoming_cv.notify_one();
        curl_multi_wakeup(multi);
        if (reactor.joinable())
            reactor.join();
        {
            std::lock_guard<std::mutex> lock(mutex);
            reactor_done = true;
        }
        completed_cv.notify_all();
        if (finisher.joinable())
            finisher.join();
    }
    void Publish(Jobs &from, Jobs::iterator it, StreamResult result)
    {
        (*it)->result = std::move(result);
        {
            std::lock_guard<std::mutex> lock(mutex);
            completed.splice(completed.end(), from, it);
        }
        completed_cv.notify_one();
    }
    void Finish()
    {
        for (;;)
        {
            std::unique_ptr<Job> job;
            {
                std::unique_lock<std::mutex> lock(mutex);
                completed_cv.wait(lock, [&] { return reactor_done || !completed.empty(); });
                if (completed.empty())
                    return;
                job = std::move(completed.front());
                completed.pop_front();
            }
            // Redis/audit and final downstream writes may block; never do those on the reactor.
            // Easy handles are already detached. Dispose of curl state before invoking user code.
            auto done = std::move(job->complete);
            auto result = std::move(job->result);
            job.reset();
            try { done(std::move(result)); } catch (...) {}
        }
    }
    void Run()
    {
        Jobs work, to_start;
        std::unordered_map<CURL *, Jobs::iterator> handles;
        const auto detach = [&](Jobs::iterator it, CURLcode rc, const char *reason = nullptr)
        {
            auto &t = (*it)->transfer;
            StreamResult result;
            try { result = FinishStream(t, rc); }
            catch (...) { result.error = "UPSTREAM_INTERNAL_ERROR"; }
            if (reason)
                result.error = reason;
            curl_multi_remove_handle(multi, t.curl);
            handles.erase(t.curl);
            curl_easy_cleanup(t.curl);
            t.curl = nullptr;
            --active;
            Publish(work, it, std::move(result));
        };
        for (;;)
        {
            {
                std::lock_guard<std::mutex> lock(mutex);
                to_start.splice(to_start.end(), incoming);
            }
            while (!to_start.empty())
            {
                auto it = to_start.begin();
                auto &job = **it;
                auto &t = job.transfer;
                StreamResult failed;
                try
                {
                    if (closing || Cancelled(&t))
                        failed.error = (closing || t.request->cancelled) ? "REQUEST_CANCELLED" : "UPSTREAM_TIMEOUT";
                    else if (!Setup(t, job.upstream, "/chat/completions", &job.body))
                        failed.error = "UPSTREAM_CREDENTIAL_OR_INIT_ERROR";
                    else
                    {
                        // Bound curl's own buffering when a downstream pauses. No HTTP/2 multiplexing here.
                        curl_easy_setopt(t.curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
                        t.started = Clock::now();
                        handles.emplace(t.curl, it);
                        if (curl_multi_add_handle(multi, t.curl) == CURLM_OK)
                        {
                            work.splice(work.end(), to_start, it);
                            ++active;
                            continue;
                        }
                        handles.erase(t.curl);
                        failed.error = "UPSTREAM_MULTI_ERROR";
                    }
                }
                catch (...) { failed.error = "UPSTREAM_INTERNAL_ERROR"; }
                if (t.curl)
                {
                    curl_easy_cleanup(t.curl);
                    t.curl = nullptr;
                }
                Publish(to_start, it, std::move(failed));
            }
            if (closing)
            {
                while (!work.empty())
                    detach(work.begin(), CURLE_ABORTED_BY_CALLBACK, "REQUEST_CANCELLED");
                // A submission accepted immediately before Stop might not have been spliced yet.
                std::lock_guard<std::mutex> lock(mutex);
                if (incoming.empty())
                    break;
                continue;
            }
            const auto collect = [&]
            {
                int left = 0;
                while (auto *msg = curl_multi_info_read(multi, &left))
                    if (msg->msg == CURLMSG_DONE)
                    {
                        const auto found = handles.find(msg->easy_handle);
                        if (found != handles.end())
                            detach(found->second, msg->data.result);
                    }
            };
            const auto now = Clock::now();
            int wait_ms = 50; // Deadline/disconnect checks even when no upstream data is arriving.
            bool paused = false;
            for (auto it = work.begin(); it != work.end();)
            {
                auto current = it++;
                auto &job = **current;
                auto &t = job.transfer;
                bool cancelled = false;
                try { cancelled = Cancelled(&t); } catch (...) { cancelled = true; }
                if (cancelled)
                    detach(current, CURLE_ABORTED_BY_CALLBACK);
                else if (t.replay_body)
                {
                    paused = true;
                    wait_ms = 20;
                    if (now - t.pause_since >= std::chrono::milliseconds(job.pause_timeout_ms))
                        detach(current, CURLE_WRITE_ERROR, "SLOW_CLIENT_TIMEOUT");
                    else if (now >= job.next_resume)
                    {
                        job.next_resume = now + std::chrono::milliseconds(20);
                        if (curl_easy_pause(t.curl, CURLPAUSE_CONT) != CURLE_OK)
                            detach(current, CURLE_WRITE_ERROR);
                    }
                }
            }
            int running = 0;
            const auto rc = curl_multi_perform(multi, &running);
            collect();
            if (rc != CURLM_OK || curl_multi_poll(multi, nullptr, 0, wait_ms, nullptr) != CURLM_OK)
            {
                while (!work.empty())
                    detach(work.begin(), CURLE_FAILED_INIT, "UPSTREAM_MULTI_ERROR");
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            else if (paused)
            {
                // A paused easy handle can make curl's poll return repeatedly without
                // forward progress. Bound the polling rate without delaying new jobs.
                const auto earliest = now + std::chrono::milliseconds(1);
                if (Clock::now() < earliest)
                {
                    std::unique_lock<std::mutex> lock(mutex);
                    incoming_cv.wait_until(lock, earliest, [&] { return closing || !incoming.empty(); });
                }
            }
        }
    }
};
AsyncUpstreamStreams::AsyncUpstreamStreams() : impl_(std::make_unique<Impl>()) {}
AsyncUpstreamStreams::~AsyncUpstreamStreams() = default;
bool AsyncUpstreamStreams::Submit(UpstreamConfig upstream, const std::string &body,
                                   UpstreamClient::HeaderSink header, BodySink data, Completion done,
                                   std::shared_ptr<RequestContext> ctx, std::size_t max, int pause_timeout_ms)
{
    auto job = std::make_unique<Impl::Job>();
    auto &t = job->transfer;
    job->upstream = std::move(upstream);
    job->body = body;
    job->complete = std::move(done);
    job->pause_timeout_ms = pause_timeout_ms;
    t.request = std::move(ctx);
    t.stream = true;
    t.max_bytes = max;
    t.header_sink = std::move(header);
    t.async_sink = std::move(data);
    t.pauses = &impl_->pauses;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->closing)
            return false;
        impl_->incoming.push_back(std::move(job));
    }
    impl_->incoming_cv.notify_one();
    curl_multi_wakeup(impl_->multi);
    return true;
}
void AsyncUpstreamStreams::Stop() { impl_->Stop(); }
long AsyncUpstreamStreams::Active() const { return impl_->active.load(); }
long AsyncUpstreamStreams::Pauses() const { return impl_->pauses.load(); }
std::size_t AsyncUpstreamStreams::PendingCompletions() const
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->completed.size();
}
} // namespace modelgate
