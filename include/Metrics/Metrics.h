#pragma once

#include <atomic>
#include <cstdint>

// Maximum observed queued bytes on a single connection, exported by the service.
struct Metrics
{

    static std::atomic<uint64_t> conn_max_send_queue_bytes;
};
