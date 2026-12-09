#include "Common/Config.h"

Config& Config::instance()
{
    static Config cfg;
    return cfg;
}
