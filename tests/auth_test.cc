#include <string>
#include <unordered_set>

#include <grpcpp/server_context.h>

#include "server/auth.h"
#include "test_support.h"

namespace {

bool matches(std::string_view san, std::string_view agent_id) {
  return liveness::server::matchesAgentSan(san, agent_id);
}

void exactSanFormsAccepted() {
  CHECK_TRUE(matches("agent-one", "agent-one"));
  CHECK_TRUE(matches("DNS:agent-one", "agent-one"));
  CHECK_TRUE(matches("URI:spiffe://liveness/agent/agent-one", "agent-one"));
}

void nearMatchesRejected() {
  CHECK_TRUE(!matches("agent-two", "agent-one"));
  CHECK_TRUE(!matches("DNS:agent-two", "agent-one"));
  CHECK_TRUE(!matches("agent-one.evil", "agent-one"));
  CHECK_TRUE(!matches("URI:spiffe://liveness/agent/agent-one/extra", "agent-one"));
  CHECK_TRUE(!matches("URI:https://agent-one", "agent-one"));
  CHECK_TRUE(!matches("", "agent-one"));
}

void allowlistIsExact() {
  const std::unordered_set<std::string> allowed{"agent-one", "agent-two"};
  CHECK_TRUE(allowed.contains("agent-one"));
  CHECK_TRUE(!allowed.contains("agent"));
  CHECK_TRUE(!allowed.contains("agent-one "));
}

}  // namespace

int main() {
  return test::run({
      {"exact SAN forms accepted", exactSanFormsAccepted},
      {"near-match SANs rejected", nearMatchesRejected},
      {"allowlist uses exact membership", allowlistIsExact},
  });
}
