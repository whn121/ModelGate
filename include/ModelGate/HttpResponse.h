#pragma once

#include <string>
#include <vector>

struct HttpResponse
{
    int status = 200;
    std::string content_type = "application/json";
    std::string body;
    std::vector<std::pair<std::string, std::string>> headers;

    static const char* reason(int code)
    {
        switch (code)
        {
            case 200: return "OK";
            case 201: return "Created";
            case 400: return "Bad Request";
            case 404: return "Not Found";
            case 405: return "Method Not Allowed";
            case 413: return "Payload Too Large";
            case 429: return "Too Many Requests";
            case 500: return "Internal Server Error";
            case 501: return "Not Implemented";
            case 502: return "Bad Gateway";
            case 503: return "Service Unavailable";
            default: return "Error";
        }
    }

    std::string serialize() const
    {
        std::string out;
        out.reserve(body.size() + 256);
        out += "HTTP/1.1 " + std::to_string(status) + " " + reason(status) + "\r\n";
        out += "Content-Type: " + content_type + "\r\n";
        out += "Content-Length: " + std::to_string(body.size()) + "\r\n";
        out += "Connection: close\r\n";
        for (const auto& h : headers)
            out += h.first + ": " + h.second + "\r\n";
        out += "\r\n";
        out += body;
        return out;
    }
};
