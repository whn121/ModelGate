#pragma once

#include <cstdint>
#include <string>

// Minimal runtime settings used by the reused Server/Reactor core.
// ModelGate-specific configuration lives in ModelGateConfig.
struct Config
{
    uint16_t port = 8080;
    std::string bind_host = "127.0.0.1";
    int io_threads = 2;
    int work_threads = 4;
    int work_queue = 128;
    int control_threads=2,control_queue=32,queue_timeout_ms=2000,control_timeout_ms=1000;
    std::string log_path="modelgate.log";
    int log_level=0;
    int max_connections = 4096;

    static Config& instance();
};
