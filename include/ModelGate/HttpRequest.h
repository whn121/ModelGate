#pragma once

#include <chrono>
#include <string>
#include <unordered_map>

struct HttpRequest
{
    std::chrono::steady_clock::time_point received_at = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point client_deadline = std::chrono::steady_clock::time_point::max();
    std::string peer_address="embedded";
    std::string method;
    std::string path;
    std::string version;
    std::unordered_map<std::string, std::string> headers;
    std::string body;
    bool keep_alive = false;

    std::string header(const std::string &name) const
    {
        auto it = headers.find(name);
        return it == headers.end() ? std::string{} : it->second;
    }
};
