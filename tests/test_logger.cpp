#include "Common/Config.h"
#include "Logger/AsyncLogger.h"
#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <unistd.h>

int main()
{
    auto &config = Config::instance();
    config.log_path = "/tmp/modelgate-log-" + std::to_string(::getpid());
    config.log_level = AsyncLogger::WARN;
    int evaluated = 0;
    auto message = [&]()
    {
        ++evaluated;
        return std::string("enabled-once");
    };
    LOG_INFO(message());
    assert(evaluated == 0);
    LOG_INFO(([]() -> std::string { throw std::runtime_error("disabled formatting executed"); })());
    LOG_WARN(message());
    assert(evaluated == 1);
    // Changing runtime configuration happens only in this single-threaded test;
    // deployed Config is fixed before starting server threads.
    config.log_level = AsyncLogger::INFO;
    LOG_INFO(message());
    assert(evaluated == 2);
    AsyncLogger::instance().stop();
    std::ifstream file(config.log_path);
    std::string line;
    int lines = 0;
    while (std::getline(file, line))
    {
        assert(line.find("enabled-once") != std::string::npos);
        ++lines;
    }
    assert(lines == 2);
    std::printf("Evidence: disabled log skipped formatting; enabled messages evaluated=%d, lines written=%d\n",
                evaluated, lines);
    std::filesystem::remove(config.log_path);
}
