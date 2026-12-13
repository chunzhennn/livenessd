#include "server/auth.h"

#include <algorithm>

#include <grpc/grpc_security_constants.h>
#include <grpcpp/security/auth_context.h>
#include <grpcpp/support/string_ref.h>

namespace liveness::server {
namespace {

std::unexpected<AuthError> failure(AuthErrorCode code, std::string detail) {
  return std::unexpected(AuthError{code, std::move(detail)});
}

}  // namespace

bool matchesAgentSan(std::string_view san, std::string_view agent_id) {
  if (san == agent_id) return true;
  const std::string dns = "DNS:" + std::string(agent_id);
  if (san == dns) return true;
  const std::string spiffe = "URI:spiffe://liveness/agent/" + std::string(agent_id);
  return san == spiffe;
}

std::string_view authErrorName(AuthErrorCode code) {
  switch (code) {
    case AuthErrorCode::unauthenticated: return "unauthenticated";
    case AuthErrorCode::peer_identity_unavailable: return "peer_identity_unavailable";
    case AuthErrorCode::san_mismatch: return "san_mismatch";
    case AuthErrorCode::not_allowed: return "not_allowed";
  }
  return "unknown";
}

std::expected<void, AuthError> authenticateAgent(
    const grpc::ServerContext& context,
    std::string_view agent_id,
    const std::unordered_set<std::string>& allowed_agents) {
  const auto auth = context.auth_context();
  if (!auth || !auth->IsPeerAuthenticated()) {
    return failure(AuthErrorCode::peer_identity_unavailable,
                   "mTLS peer identity is unavailable");
  }
  if (!allowed_agents.empty() && !allowed_agents.contains(std::string(agent_id))) {
    return failure(AuthErrorCode::not_allowed,
                   "requested agent is not present in the configured allowlist");
  }
  const auto values = auth->FindPropertyValues(GRPC_X509_SAN_PROPERTY_NAME);
  if (std::any_of(values.begin(), values.end(), [&](const grpc::string_ref& value) {
        return matchesAgentSan(std::string_view(value.data(), value.size()), agent_id);
      })) {
    return {};
  }
  return failure(AuthErrorCode::san_mismatch,
                 "requested agent id does not match the client certificate SAN");
}

}  // namespace liveness::server
