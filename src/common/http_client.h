#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "common/error.h"

namespace liveness {

struct HttpRequest {
  std::string url;
  std::string method{"GET"};
  std::vector<std::pair<std::string, std::string>> headers;
  std::string body;
  std::uint32_t timeout_ms{5000};
  bool verify_tls{true};
  std::size_t max_response_header_bytes{64 * 1024};
  std::size_t max_response_body_bytes{64 * 1024};
};

struct HttpResponse {
  int status_code{0};
  std::string reason;
  std::vector<std::pair<std::string, std::string>> headers;
  std::string body;
  bool body_truncated{false};
};

// Performs one HTTP/1.1 request without redirects. The timeout covers DNS,
// connection establishment, TLS negotiation, and all reads and writes.
// Any transport or protocol failure is returned as an Error; a successful
// result always contains a complete HTTP status line.
Result<HttpResponse> performHttpRequest(const HttpRequest& request) noexcept;

}  // namespace liveness
