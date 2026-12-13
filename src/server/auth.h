#pragma once

#include <expected>
#include <string>
#include <string_view>
#include <unordered_set>

#include <grpcpp/server_context.h>

namespace liveness::server {

enum class AuthErrorCode {
  unauthenticated,
  peer_identity_unavailable,
  san_mismatch,
  not_allowed,
};

struct AuthError {
  AuthErrorCode code{AuthErrorCode::unauthenticated};
  std::string detail;
};

std::string_view authErrorName(AuthErrorCode code);

// Exact SAN matching. grpc exposes DNS SANs either as a bare name or with a
// "DNS:" prefix; explicit SPIFFE URI SANs are also accepted.
bool matchesAgentSan(std::string_view san, std::string_view agent_id);

// Authenticates the peer certificate and authorizes the requested agent id.
// The returned detail is for server logs only and must not be sent verbatim to
// untrusted clients.
std::expected<void, AuthError> authenticateAgent(
    const grpc::ServerContext& context,
    std::string_view agent_id,
    const std::unordered_set<std::string>& allowed_agents);

}  // namespace liveness::server
