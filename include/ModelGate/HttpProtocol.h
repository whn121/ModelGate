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
    explicit HttpProtocol(std::size_t max_body = 1024 * 1024) : max_body_(max_body) {}
    ParseResult parse(Buffer &buffer) override;
    std::string encode(const std::any &message) const override;
    std::any getMessage() override;
    void reset() override;
    std::optional<std::any> getErrorResponse() override;

  private:
    std::size_t max_body_;
    int error_status_ = 400;
    HttpRequest request_;
    bool has_request_{false};
};
