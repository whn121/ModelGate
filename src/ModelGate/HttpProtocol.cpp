#include "Net/Buffer.h"
#include "HttpProtocol.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <sstream>

namespace
{
    std::string trim(std::string s)
    {
        auto not_space = [](unsigned char c) { return !std::isspace(c); };
        s.erase(s.begin(), std::find_if(s.begin(), s.end(), not_space));
        s.erase(std::find_if(s.rbegin(), s.rend(), not_space).base(), s.end());
        return s;
    }

    std::string lower(std::string s)
    {
        for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    }
}

ParseResult HttpProtocol::parse(Buffer& buffer)
{
    has_request_ = false;
    const std::size_t available = buffer.getreadable();
    const char* data = buffer.peek();
    if (!data || available == 0) return ParseResult::NEED_MORE;

    const std::string raw(data, available);
    const auto head_end = raw.find("\r\n\r\n");
    if (head_end == std::string::npos)
    {
        return available > 64 * 1024 ? ParseResult::ERROR : ParseResult::NEED_MORE;
    }
    if (head_end > 64 * 1024) return ParseResult::ERROR;

    std::istringstream head(raw.substr(0, head_end));
    std::string request_line;
    if (!std::getline(head, request_line)) return ParseResult::ERROR;
    if (!request_line.empty() && request_line.back() == '\r') request_line.pop_back();

    std::istringstream line(request_line);
    HttpRequest req;
    if (!(line >> req.method >> req.path >> req.version)) return ParseResult::ERROR;
    if (req.method.empty() || req.path.empty() || req.path.front() != '/') return ParseResult::ERROR;
    if (req.version != "HTTP/1.0" && req.version != "HTTP/1.1") return ParseResult::ERROR;

    std::string header_line;
    while (std::getline(head, header_line))
    {
        if (!header_line.empty() && header_line.back() == '\r') header_line.pop_back();
        if (header_line.empty()) continue;
        const auto colon = header_line.find(':');
        if (colon == std::string::npos) return ParseResult::ERROR;
        std::string name = lower(trim(header_line.substr(0, colon)));
        std::string value = trim(header_line.substr(colon + 1));
        if (name.empty()) return ParseResult::ERROR;
        req.headers[name] = value;
    }

    if (req.headers.count("transfer-encoding"))
        return ParseResult::ERROR;  // phase 2: only Content-Length

    std::size_t content_length = 0;
    auto it = req.headers.find("content-length");
    if (it != req.headers.end())
    {
        if (it->second.empty()) return ParseResult::ERROR;
        char* end = nullptr;
        const unsigned long long parsed = std::strtoull(it->second.c_str(), &end, 10);
        if (!end || *end != '\0' || parsed > 1024 * 1024) return ParseResult::ERROR;
        content_length = static_cast<std::size_t>(parsed);
    }
    if (available < head_end + 4 + content_length) return ParseResult::NEED_MORE;
    if (content_length > 0)
        req.body = raw.substr(head_end + 4, content_length);

    request_ = std::move(req);
    has_request_ = true;
    buffer.moveReadPtr(head_end + 4 + content_length);
    return ParseResult::OK;
}

std::string HttpProtocol::encode(const std::any& message) const
{
    if (const auto* response = std::any_cast<HttpResponse>(&message))
        return response->serialize();
    if (const auto* text = std::any_cast<std::string>(&message))
        return *text;
    return {};
}

std::any HttpProtocol::getMessage()
{
    return request_;
}

void HttpProtocol::reset()
{
    request_ = HttpRequest{};
    has_request_ = false;
}

std::optional<std::any> HttpProtocol::getErrorResponse()
{
    HttpResponse response;
    response.status = 400;
    response.body = "{\"error\":\"BAD_HTTP_REQUEST\"}";
    return std::any(response);
}
