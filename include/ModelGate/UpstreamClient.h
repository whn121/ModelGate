#pragma once
#include "ModelGateConfig.h"
#include "RequestContext.h"
#include <functional>
#include <memory>
#include <optional>
namespace modelgate
{
struct LlamaLoadSample
{
    unsigned deferred = 0, processing = 0, slots = 0;
    double context_fraction = 0;
    std::chrono::steady_clock::time_point sampled_at;
    std::optional<double> kv_fraction{};
};
struct UpstreamTimings
{
    double connect = 0, first_byte = 0, first_body = 0, total = 0;
};
struct UpstreamResponse
{
    bool transport_ok = false, safe_retry = false;
    int status = 0;
    std::string body, error, retry_after;
    UpstreamTimings timings;
};
struct StreamResult
{
    bool ok = false, safe_retry = false;
    int status = 0;
    std::string error, body, retry_after;
    UpstreamTimings timings;
};
class UpstreamClient
{
  public:
    static UpstreamResponse Complete(const UpstreamConfig &, const std::string &,
                                     const std::shared_ptr<RequestContext> & = {},
                                     std::size_t max_bytes = 8 * 1024 * 1024);
    static bool Probe(const UpstreamConfig &, int timeout_ms = 2000);
    static std::optional<LlamaLoadSample> SampleLlamaLoad(const UpstreamConfig &);
    using HeaderSink = std::function<bool(int, const std::string &)>;
    using DataSink = std::function<bool(const char *, std::size_t)>;
    static StreamResult Stream(const UpstreamConfig &, const std::string &, const HeaderSink &,
                               const DataSink &, const std::shared_ptr<RequestContext> & = {},
                               std::size_t max_bytes = 8 * 1024 * 1024);
};
// One transport owner, one completion owner. Transfer callbacks must not block.
class AsyncUpstreamStreams
{
  public:
    enum class Write { Accepted, Pause, Abort };
    using BodySink = std::function<Write(const char *, std::size_t)>;
    using Completion = std::function<void(StreamResult)>;
    AsyncUpstreamStreams();
    ~AsyncUpstreamStreams();
    AsyncUpstreamStreams(const AsyncUpstreamStreams &) = delete;
    AsyncUpstreamStreams &operator=(const AsyncUpstreamStreams &) = delete;
    bool Submit(UpstreamConfig, const std::string &, UpstreamClient::HeaderSink, BodySink, Completion,
                std::shared_ptr<RequestContext>, std::size_t, int pause_timeout_ms);
    void Stop();
    long Active() const;
    long Pauses() const;
    std::size_t PendingCompletions() const;
  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace modelgate
