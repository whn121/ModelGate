#include "Metrics/Metrics.h"

std::atomic<uint64_t> Metrics::conn_max_send_queue_bytes{0};
