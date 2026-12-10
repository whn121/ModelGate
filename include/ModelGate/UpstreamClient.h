#pragma once
#include "ModelGateConfig.h"
#include "RequestContext.h"
#include <functional>
#include <memory>
namespace modelgate
{
struct UpstreamResponse
{
    bool transport_ok = false, safe_retry = false;
    int status = 0;
    std::string body, error, retry_after;
};
struct StreamResult
{
    bool ok = false, headers_sent = false, body_sent = false, safe_retry = false;
    int status = 0;
    std::string error, body, retry_after;
};
class UpstreamClient
{
  public:
    static UpstreamResponse Complete(const UpstreamConfig &, const std::string &,
                                     const std::shared_ptr<RequestContext> & = {},
                                     std::size_t max_bytes = 8 * 1024 * 1024);
    static bool Probe(const UpstreamConfig &, int timeout_ms = 2000);
    using HeaderSink = std::function<bool(int, const std::string &)>;
    using DataSink = std::function<bool(const char *, std::size_t)>;
    static StreamResult Stream(const UpstreamConfig &, const std::string &, const HeaderSink &,
                               const DataSink &, const std::shared_ptr<RequestContext> & = {},
                               std::size_t max_bytes = 8 * 1024 * 1024);
};
} // namespace modelgate
