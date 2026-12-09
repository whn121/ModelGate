#include "Net/Buffer.h"
#include "HttpProtocol.h"

#include <cassert>
#include <string>

namespace
{
    void append(Buffer& b, const std::string& s)
    {
        b.bufferAppend(s.data(), s.size());
    }
}

int main()
{
    {
        Buffer b;
        append(b, "GET /healthz HTTP/1.1\r\nHost: localhost\r\n\r\n");
        HttpProtocol p;
        assert(p.parse(b) == ParseResult::OK);
        const auto req = std::any_cast<HttpRequest>(p.getMessage());
        assert(req.method == "GET");
        assert(req.path == "/healthz");
        assert(req.version == "HTTP/1.1");
        assert(req.header("host") == "localhost");
        assert(req.body.empty());
    }

    {
        Buffer b;
        append(b, "POST /v1/chat/completions HTTP/1.1\r\nContent-Length: 7\r\n\r\n{\"a\":1}");
        HttpProtocol p;
        assert(p.parse(b) == ParseResult::OK);
        const auto req = std::any_cast<HttpRequest>(p.getMessage());
        assert(req.body == "{\"a\":1}");
    }

    {
        Buffer b;
        append(b, "POST /x HTTP/1.1\r\nContent-Length: 3\r\n\r\nab");
        HttpProtocol p;
        assert(p.parse(b) == ParseResult::NEED_MORE);
        append(b, "c");
        assert(p.parse(b) == ParseResult::OK);
        const auto req = std::any_cast<HttpRequest>(p.getMessage());
        assert(req.body == "abc");
    }

    {
        Buffer b;
        append(b, "GET /bad HTTP/1.1\r\nBroken\r\n\r\n");
        HttpProtocol p;
        assert(p.parse(b) == ParseResult::ERROR);
    }

    return 0;
}
