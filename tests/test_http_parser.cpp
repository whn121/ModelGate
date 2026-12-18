#include "Net/Buffer.h"
#include "HttpProtocol.h"

#include <cassert>
#include <cstdio>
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

    for(const std::string bad : {"Host : x", "Host: ", "Authorization: Bearer a\r\nAuthorization: Bearer b", "X-Foo: v\x01"}) {
        Buffer b; append(b, "GET / HTTP/1.1\r\nHost: x\r\n"+bad+"\r\n\r\n");
        HttpProtocol p;assert(p.parse(b)==ParseResult::ERROR);
    }
    {
        Buffer b;append(b,"GET / HTTP/1.1\r\nHost: x\nX-Test: y\r\n\r\n");
        HttpProtocol p;assert(p.parse(b)==ParseResult::ERROR);
    }
    {
        Buffer b;append(b,"POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 1048577\r\n\r\n");
        HttpProtocol p;assert(p.parse(b)==ParseResult::ERROR);
        auto error=std::any_cast<HttpResponse>(p.getErrorResponse().value());assert(error.status==413);
    }
    for (const std::string &value : {std::string("\vbad"), std::string("bad\f"), std::string(1, '\0')})
    {
        Buffer b;
        append(b, "GET / HTTP/1.1\r\nHost: x\r\nX-Test: " + value + "\r\n\r\n");
        HttpProtocol p;
        assert(p.parse(b) == ParseResult::ERROR);
    }
    std::puts("Evidence: complete HTTP requests parsed; partial body NEED_MORE -> OK; "
              "duplicate Content-Length rejected; oversized body -> 413");
    return 0;
}
