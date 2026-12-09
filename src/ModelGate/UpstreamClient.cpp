#include "UpstreamClient.h"

#include <curl/curl.h>

#include <cstdlib>
#include <mutex>
#include <stdexcept>
#include <string>

namespace
{
    std::once_flag g_curl_once;
    CURLcode g_curl_init = CURLE_OK;

    void ensure_curl()
    {
        std::call_once(g_curl_once, [] { g_curl_init = curl_global_init(CURL_GLOBAL_DEFAULT); });
        if (g_curl_init != CURLE_OK) throw std::runtime_error("CURL_GLOBAL_INIT_FAILED");
    }

    std::size_t write_body(char* data, std::size_t size, std::size_t count, void* user)
    {
        if (size != 0 && count > static_cast<std::size_t>(-1) / size) return 0;
        const std::size_t bytes = size * count;
        auto* out = static_cast<std::string*>(user);
        constexpr std::size_t kMax = 8 * 1024 * 1024;
        if (bytes > kMax - out->size()) return 0;
        out->append(data, bytes);
        return bytes;
    }

    std::string endpoint(const std::string& base, const std::string& suffix)
    {
        std::string url = base;
        while (!url.empty() && url.back() == '/') url.pop_back();
        return url + suffix;
    }

    struct curl_slist* headers_for(const modelgate::UpstreamConfig& upstream, struct curl_slist* raw)
    {
        raw = curl_slist_append(raw, "Content-Type: application/json");
        if (!upstream.api_key_env.empty())
        {
            const char* key = std::getenv(upstream.api_key_env.c_str());
            if (key && *key)
            {
                const std::string auth = std::string("Authorization: Bearer ") + key;
                raw = curl_slist_append(raw, auth.c_str());
            }
        }
        return raw;
    }

    struct StreamContext
    {
        const modelgate::UpstreamClient::HeaderSink* headers = nullptr;
        const modelgate::UpstreamClient::DataSink* data = nullptr;
        int status = 0;
        std::string content_type;
        bool headers_called = false;
        bool body_sent = false;
        std::string buffered;
    };

    std::size_t stream_header(char* data, std::size_t size, std::size_t count, void* user)
    {
        if (size != 0 && count > static_cast<std::size_t>(-1) / size) return 0;
        const std::size_t bytes = size * count;
        auto* ctx = static_cast<StreamContext*>(user);
        std::string line(data, bytes);
        if (line.rfind("HTTP/", 0) == 0)
        {
            const auto sp = line.find(' ');
            if (sp != std::string::npos)
                ctx->status = std::atoi(line.c_str() + sp + 1);
        }
        else if (line.rfind("Content-Type:", 0) == 0 || line.rfind("content-type:", 0) == 0)
        {
            auto value = line.substr(line.find(':') + 1);
            while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.erase(value.begin());
            while (!value.empty() && (value.back() == '\r' || value.back() == '\n' || value.back() == ' ')) value.pop_back();
            ctx->content_type = value;
        }
        else if (line == "\r\n" || line == "\n")
        {
            if (ctx->status >= 200 && ctx->status < 300 && !ctx->headers_called)
            {
                ctx->headers_called = true;
                if (ctx->headers && !(*ctx->headers)(ctx->status, ctx->content_type))
                    return 0;
            }
        }
        return bytes;
    }

    std::size_t stream_body(char* data, std::size_t size, std::size_t count, void* user)
    {
        if (size != 0 && count > static_cast<std::size_t>(-1) / size) return 0;
        const std::size_t bytes = size * count;
        auto* ctx = static_cast<StreamContext*>(user);
        if (ctx->status >= 200 && ctx->status < 300 && ctx->headers_called)
        {
            if (ctx->data && !(*ctx->data)(data, bytes)) return 0;
            ctx->body_sent = true;
            return bytes;
        }
        constexpr std::size_t kMax = 8 * 1024 * 1024;
        if (bytes > kMax - ctx->buffered.size()) return 0;
        ctx->buffered.append(data, bytes);
        return bytes;
    }
}

namespace modelgate
{
    UpstreamResponse UpstreamClient::Complete(const UpstreamConfig& upstream, const std::string& body)
    {
        UpstreamResponse result;
        try { ensure_curl(); }
        catch (const std::exception& e) { result.error = e.what(); return result; }

        CURL* raw = curl_easy_init();
        if (!raw) { result.error = "CURL_EASY_INIT_FAILED"; return result; }
        struct CurlHandle { CURL* h; ~CurlHandle() { curl_easy_cleanup(h); } } handle{raw};

        struct curl_slist* raw_headers = headers_for(upstream, nullptr);
        struct HeaderList { curl_slist* h; ~HeaderList() { curl_slist_free_all(h); } } headers{raw_headers};

        const std::string url = endpoint(upstream.base_url, "/chat/completions");
        curl_easy_setopt(raw, CURLOPT_URL, url.c_str());
        curl_easy_setopt(raw, CURLOPT_HTTPHEADER, raw_headers);
        curl_easy_setopt(raw, CURLOPT_POST, 1L);
        curl_easy_setopt(raw, CURLOPT_POSTFIELDS, body.data());
        curl_easy_setopt(raw, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
        curl_easy_setopt(raw, CURLOPT_WRITEFUNCTION, write_body);
        curl_easy_setopt(raw, CURLOPT_WRITEDATA, &result.body);
        curl_easy_setopt(raw, CURLOPT_CONNECTTIMEOUT_MS, 3000L);
        curl_easy_setopt(raw, CURLOPT_TIMEOUT_MS, upstream.timeout_ms);
        curl_easy_setopt(raw, CURLOPT_NOSIGNAL, 1L);

        const CURLcode code = curl_easy_perform(raw);
        if (code != CURLE_OK)
        {
            result.error = (code == CURLE_OPERATION_TIMEDOUT) ? "UPSTREAM_TIMEOUT" : "UPSTREAM_CONNECT_ERROR";
            return result;
        }

        long status = 0;
        curl_easy_getinfo(raw, CURLINFO_RESPONSE_CODE, &status);
        result.transport_ok = true;
        result.status = static_cast<int>(status);
        return result;
    }

    bool UpstreamClient::Probe(const UpstreamConfig& upstream, int timeout_ms)
    {
        try { ensure_curl(); }
        catch (...) { return false; }

        CURL* raw = curl_easy_init();
        if (!raw) return false;
        struct CurlHandle { CURL* h; ~CurlHandle() { curl_easy_cleanup(h); } } handle{raw};

        struct curl_slist* raw_headers = headers_for(upstream, nullptr);
        struct HeaderList { curl_slist* h; ~HeaderList() { curl_slist_free_all(h); } } headers{raw_headers};

        std::string sink;
        const std::string url = endpoint(upstream.base_url, "/models");
        curl_easy_setopt(raw, CURLOPT_URL, url.c_str());
        curl_easy_setopt(raw, CURLOPT_HTTPHEADER, raw_headers);
        curl_easy_setopt(raw, CURLOPT_HTTPGET, 1L);
        curl_easy_setopt(raw, CURLOPT_WRITEFUNCTION, write_body);
        curl_easy_setopt(raw, CURLOPT_WRITEDATA, &sink);
        curl_easy_setopt(raw, CURLOPT_CONNECTTIMEOUT_MS, 1000L);
        curl_easy_setopt(raw, CURLOPT_TIMEOUT_MS, static_cast<long>(timeout_ms));
        curl_easy_setopt(raw, CURLOPT_NOSIGNAL, 1L);

        if (curl_easy_perform(raw) != CURLE_OK) return false;
        long status = 0;
        curl_easy_getinfo(raw, CURLINFO_RESPONSE_CODE, &status);
        return status >= 200 && status < 300;
    }

    StreamResult UpstreamClient::Stream(const UpstreamConfig& upstream, const std::string& body,
                                        const HeaderSink& on_headers, const DataSink& on_data)
    {
        StreamResult result;
        try { ensure_curl(); }
        catch (const std::exception& e) { result.error = e.what(); return result; }

        CURL* raw = curl_easy_init();
        if (!raw) { result.error = "CURL_EASY_INIT_FAILED"; return result; }
        struct CurlHandle { CURL* h; ~CurlHandle() { curl_easy_cleanup(h); } } handle{raw};

        struct curl_slist* raw_headers = headers_for(upstream, nullptr);
        struct HeaderList { curl_slist* h; ~HeaderList() { curl_slist_free_all(h); } } headers{raw_headers};

        StreamContext ctx;
        ctx.headers = &on_headers;
        ctx.data = &on_data;

        const std::string url = endpoint(upstream.base_url, "/chat/completions");
        curl_easy_setopt(raw, CURLOPT_URL, url.c_str());
        curl_easy_setopt(raw, CURLOPT_HTTPHEADER, raw_headers);
        curl_easy_setopt(raw, CURLOPT_POST, 1L);
        curl_easy_setopt(raw, CURLOPT_POSTFIELDS, body.data());
        curl_easy_setopt(raw, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
        curl_easy_setopt(raw, CURLOPT_HEADERFUNCTION, stream_header);
        curl_easy_setopt(raw, CURLOPT_HEADERDATA, &ctx);
        curl_easy_setopt(raw, CURLOPT_WRITEFUNCTION, stream_body);
        curl_easy_setopt(raw, CURLOPT_WRITEDATA, &ctx);
        curl_easy_setopt(raw, CURLOPT_CONNECTTIMEOUT_MS, 3000L);
        curl_easy_setopt(raw, CURLOPT_TIMEOUT_MS, upstream.timeout_ms);
        curl_easy_setopt(raw, CURLOPT_NOSIGNAL, 1L);

        const CURLcode code = curl_easy_perform(raw);
        result.status = ctx.status;
        result.headers_sent = ctx.headers_called;
        result.body_sent = ctx.body_sent;
        if (code != CURLE_OK)
        {
            result.error = (code == CURLE_OPERATION_TIMEDOUT)
                ? "UPSTREAM_TIMEOUT"
                : (ctx.body_sent ? "STREAM_ABORTED_AFTER_BYTES" : "UPSTREAM_CONNECT_ERROR");
            result.body = ctx.buffered;
            return result;
        }
        result.ok = ctx.status >= 200 && ctx.status < 300 && ctx.headers_called;
        result.body = ctx.buffered;
        if (!result.ok && result.error.empty()) result.error = "UPSTREAM_NON_2XX";
        return result;
    }
}
