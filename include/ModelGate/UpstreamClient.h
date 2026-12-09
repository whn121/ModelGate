#pragma once

#include "ModelGateConfig.h"

#include <functional>
#include <string>

namespace modelgate
{
    struct UpstreamResponse
    {
        bool transport_ok = false;
        int status = 0;
        std::string body;
        std::string error;
    };

    struct StreamResult
    {
        bool ok = false;          // 2xx and streamed
        bool headers_sent = false;
        bool body_sent = false;
        int status = 0;
        std::string error;
        std::string body;         // only for non-2xx/error responses
    };

    class UpstreamClient
    {
    public:
        static UpstreamResponse Complete(const UpstreamConfig& upstream, const std::string& body);
        static bool Probe(const UpstreamConfig& upstream, int timeout_ms = 2000);

        using HeaderSink = std::function<bool(int status, const std::string& content_type)>;
        using DataSink = std::function<bool(const char* data, std::size_t size)>;
        static StreamResult Stream(const UpstreamConfig& upstream, const std::string& body,
                                   const HeaderSink& on_headers, const DataSink& on_data);
    };
}
