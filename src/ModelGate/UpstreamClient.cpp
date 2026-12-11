#include "UpstreamClient.h"
#include <algorithm>
#include <cctype>
#include <curl/curl.h>
#include <mutex>
#include <stdexcept>
namespace modelgate
{
namespace
{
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
    bool stream = false, committed = false, body_sent = false, too_large = false, done = false,
         callback_failed = false;
    int status = 0;
    std::size_t max_bytes = 8 * 1024 * 1024, header_bytes = 0;
    std::string body, type, retry_after, line;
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
        if (!j.is_object() || !j.contains("usage") || !j["usage"].is_object())
            return;
        auto u = j["usage"];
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
            t->retry_after.clear();
        }
        else if (s == "\r\n" || s == "\n")
        {
            if (t->stream && t->status >= 200 && t->status < 300 && !t->committed)
            {
                if (Lower(t->type).rfind("text/event-stream", 0) != 0)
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
                    t->type = v;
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
        if (t->stream && t->committed)
        {
            // Parse only bounded SSE lines to capture final usage and DONE. No output retention.
            for (size_t i = 0; i < n; ++i)
            {
                if (p[i] == '\n')
                {
                    auto l = Trim(t->line);
                    if (l.rfind("data:", 0) == 0)
                    {
                        auto d = Trim(l.substr(5));
                        if (d == "[DONE]")
                            t->done = true;
                        else
                            Usage(t, d);
                    }
                    t->line.clear();
                }
                else
                {
                    if (t->line.size() >= 65536)
                    {
                        t->too_large = true;
                        return 0;
                    }
                    t->line += p[i];
                }
            }
            if (!t->data_sink(p, n))
                return 0;
            t->body_sent = true;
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
bool Safe(CURLcode c)
{
    return c == CURLE_COULDNT_CONNECT || c == CURLE_COULDNT_RESOLVE_HOST || c == CURLE_COULDNT_RESOLVE_PROXY;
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
        const auto rc = curl_easy_perform(t.curl);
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
        const auto rc = curl_easy_perform(t.curl);
        r.status = t.status;
        r.headers_sent = t.committed;
        r.body_sent = t.body_sent;
        r.body = std::move(t.body);
        r.retry_after = t.retry_after;
        if (rc != CURLE_OK)
        {
            r.error = Error(t, rc);
            r.safe_retry = Safe(rc);
            return r;
        }
        r.ok = t.status >= 200 && t.status < 300 && t.committed && t.done;
        if (!r.ok)
            r.error = t.committed ? "STREAM_TRUNCATED" : "UPSTREAM_NON_2XX";
    }
    catch (...)
    {
        r.error = "UPSTREAM_INTERNAL_ERROR";
    }
    return r;
}
} // namespace modelgate
