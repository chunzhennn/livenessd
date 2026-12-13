#include "common/crypto.h"
#include "common/http_client.h"
#include "server/webhook.h"

namespace liveness::server {

Result<void> WebhookDispatcher::send(const WebhookConfig& config, const Event& event,
                                      std::string_view body) {
  HttpRequest request;
  request.url = config.url;
  request.method = "POST";
  request.body = std::string(body);
  request.timeout_ms = config.timeout_ms;
  request.verify_tls = config.verify_tls;
  request.max_response_body_bytes = 4096;
  request.headers = {
      {"Content-Type", "application/json"},
      {"X-Liveness-Event-Id", event.id},
      {"User-Agent", "livenessd/0.1"},
  };
  if (!config.signing_secret.empty()) {
    request.headers.emplace_back("X-Liveness-Signature",
                                 "sha256=" + hmacSha256Hex(config.signing_secret, request.body));
  }
  auto response = performHttpRequest(request);
  if (!response) return std::unexpected(response.error());
  if (response->status_code < 200 || response->status_code >= 300) {
    return failVoid(ErrorCode::unavailable,
                    "webhook endpoint returned HTTP status " +
                        std::to_string(response->status_code));
  }
  return {};
}

}  // namespace liveness::server
