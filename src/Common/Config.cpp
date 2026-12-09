#include "Common/Config.h"

#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>

Config& Config::instance()
{
    static Config cfg;
    return cfg;
}

void Config::parseArgs(int argc, char* argv[])
{
    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        if (arg.rfind("--port=", 0) == 0)
            port = static_cast<uint16_t>(std::stoi(arg.substr(7)));
        else if (arg.rfind("--bind-host=", 0) == 0)
            bind_host = arg.substr(12);
        else if (arg.rfind("--io=", 0) == 0)
            io_threads = std::stoi(arg.substr(5));
        else if (arg.rfind("--work=", 0) == 0)
            work_threads = std::stoi(arg.substr(7));
        else if (arg == "--help" || arg == "-h")
        {
            std::cout << "Usage: modelgate --config=FILE [--port=N] [--bind-host=HOST] "
                         "[--io=N] [--work=N]\n";
            std::exit(0);
        }
        else
        {
            throw std::invalid_argument("unknown option: " + arg);
        }
    }
}
