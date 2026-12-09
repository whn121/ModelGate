#include "Metrics/Metrics.h"

std::atomic<uint64_t> Metrics::bytes_read{0};
std::atomic<uint64_t> Metrics::bytes_written{0};

std::atomic<uint64_t> Metrics::conn_rejected_pending_full{0};
std::atomic<uint64_t> Metrics::conn_rejected_submit_failed{0};
std::atomic<uint64_t> Metrics::conn_closed_send_high_water{0};
std::atomic<uint64_t> Metrics::conn_max_send_queue_bytes{0};
std::atomic<uint64_t> Metrics::conn_backpressure_paused{0};
std::atomic<uint64_t> Metrics::conn_backpressure_resumed{0};

std::atomic<uint64_t> Metrics::connection_constructed{0};
std::atomic<uint64_t> Metrics::connection_destructed{0};
