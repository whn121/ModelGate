#pragma once

#include <atomic>
#include <cstdint>

// Process-wide counters used by the networking layer.
struct Metrics
{
    static std::atomic<uint64_t> bytes_read;
    static std::atomic<uint64_t> bytes_written;

    static std::atomic<uint64_t> conn_rejected_pending_full;
    static std::atomic<uint64_t> conn_rejected_submit_failed;
    static std::atomic<uint64_t> conn_closed_send_high_water;
    static std::atomic<uint64_t> conn_max_send_queue_bytes;
    static std::atomic<uint64_t> conn_backpressure_paused;
    static std::atomic<uint64_t> conn_backpressure_resumed;

    static std::atomic<uint64_t> connection_constructed;
    static std::atomic<uint64_t> connection_destructed;
};
