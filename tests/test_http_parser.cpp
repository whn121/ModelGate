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
        append(b, "POST /v1/chat/completions HTTP/1.1\r\nHost: localhost\r\n"
                  "Content-Length: 7\r\n\r\n{\"a\":1}");
        HttpProtocol p;
        assert(p.parse(b) == ParseResult::OK);
        const auto req = std::any_cast<HttpRequest>(p.getMessage());
        assert(req.body == "{\"a\":1}");
    }

    {
        Buffer b;
        append(b, "POST /x HTTP/1.1\r\nHost: localhost\r\nContent-Length: 3\r\n\r\nab");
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

    {
        // HTTP/1.1 requires Host.
        Buffer b;
        append(b, "GET /x HTTP/1.1\r\n\r\n");
        HttpProtocol p;
        assert(p.parse(b) == ParseResult::ERROR);
    }

    {
        // Ambiguous request smuggling primitive: duplicate Content-Length.
        Buffer b;
        append(b, "POST /x HTTP/1.1\r\nHost: x\r\nContent-Length: 1\r\nContent-Length: 2\r\n\r\nab");
        HttpProtocol p;
        assert(p.parse(b) == ParseResult::ERROR);
    }

    {
        // Duplicate Host is rejected.
        Buffer b;
        append(b, "GET /x HTTP/1.1\r\nHost: a\r\nHost: b\r\n\r\n");
        HttpProtocol p;
        assert(p.parse(b) == ParseResult::ERROR);
    }

    {
        // Header field names must be HTTP tokens.
        Buffer b;
        append(b, "GET /x HTTP/1.1\r\nHost: x\r\nBad Header: v\r\n\r\n");
        HttpProtocol p;
        assert(p.parse(b) == ParseResult::ERROR);
    }

    {
        // No extra request-target/version tokens.
        Buffer b;
        append(b, "GET /x HTTP/1.1 junk\r\nHost: x\r\n\r\n");
        HttpProtocol p;
        assert(p.parse(b) == ParseResult::ERROR);
    }

    {
        // HTTP/1.0 may omit Host.
        Buffer b;
        append(b, "GET /x HTTP/1.0\r\n\r\n");
        HttpProtocol p;
        assert(p.parse(b) == ParseResult::OK);
    }

    {
        // Transfer-Encoding is intentionally unsupported.
        Buffer b;
        append(b, "POST /x HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n");
        HttpProtocol p;
        assert(p.parse(b) == ParseResult::ERROR);
    }

    return 0;
}
