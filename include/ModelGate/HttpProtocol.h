#pragma once

#include "HttpRequest.h"
#include "HttpResponse.h"
#include "Protocol/Protocol.h"

#include <any>
#include <optional>
#include <string>

class HttpProtocol final : public Protocol
{
public:
    ParseResult parse(Buffer& buffer) override;
    std::string encode(const std::any& message) const override;
    std::any getMessage() override;
    void reset() override;
    std::optional<std::any> getErrorResponse() override;

private:
    HttpRequest request_;
    bool has_request_{false};
};
