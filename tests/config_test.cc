#include <filesystem>
#include <fstream>
#include <stdexcept>

#include "common/config.h"
#include "common/model.h"
#include "common/validation.h"
#include "test_support.h"

namespace {

std::filesystem::path temporaryDirectory() {
  const auto path = std::filesystem::temp_directory_path() / ("liveness-config-test-" + liveness::newUuid());
  std::filesystem::create_directories(path);
  return path;
}

void write(const std::filesystem::path& path, const std::string& contents) {
  std::ofstream output(path);
  output << contents;
  if (!output) throw std::runtime_error("cannot write test config");
}

void validAgentConfig() {
  const auto directory = temporaryDirectory();
  const auto path = directory / "agent.yaml";
  write(path, R"(
agent_id: agent-one
server_address: 127.0.0.1:50051
heartbeat_interval_ms: 1000
tls:
  ca_cert: ca.pem
  certificate: agent.pem
  private_key: agent.key
groups:
  - name: web
    interval_ms: 1000
    concurrency: 2
    timeout_ms: 500
    targets:
      - id: site
        type: https
        url: https://example.com/health
      - id: host
        type: ping
        host: 127.0.0.1
        timeout_ms: 200
)");
  const auto loaded = liveness::loadAgentConfig(path.string());
  CHECK_TRUE(loaded.has_value());
  const auto& config = *loaded;
  CHECK_EQ(config.agent_id, "agent-one");
  CHECK_EQ(config.groups.size(), 1U);
  CHECK_EQ(config.groups[0].targets().size(), 2);
  CHECK_EQ(config.groups[0].targets(0).timeout_ms(), 500U);
  CHECK_TRUE(config.groups[0].targets(0).verify_tls());
  CHECK_EQ(config.groups[0].targets(0).expected_status_max(), 399U);
  CHECK_EQ(config.groups[0].targets(1).expected_status_min(), 200U);
  std::filesystem::remove_all(directory);
}

void duplicateTargetRejected() {
  const auto directory = temporaryDirectory();
  const auto path = directory / "agent.yaml";
  write(path, R"(
agent_id: agent-one
server_address: localhost:50051
tls: {ca_cert: ca.pem, certificate: agent.pem, private_key: agent.key}
groups:
  - name: web
    interval_ms: 1000
    concurrency: 1
    timeout_ms: 500
    targets:
      - {id: same, type: http, url: "http://localhost"}
      - {id: same, type: ping, host: localhost}
)");
  const auto loaded = liveness::loadAgentConfig(path.string());
  CHECK_TRUE(!loaded.has_value());
  CHECK_TRUE(loaded.error().message.find("duplicate id") != std::string::npos);
  std::filesystem::remove_all(directory);
}

void validServerConfig() {
  const auto directory = temporaryDirectory();
  const auto path = directory / "server.yaml";
  write(path, R"(
listen_address: 127.0.0.1:50051
allowed_agents: [agent-one]
heartbeat_interval_ms: 1000
heartbeat_timeout_ms: 3000
tls: {ca_cert: ca.pem, certificate: server.pem, private_key: server.key}
limits: {max_groups_per_agent: 10, max_targets_per_group: 100, max_group_concurrency: 8}
webhooks:
  - url: https://hooks.example.com/liveness
    signing_secret: test-secret-0123456789
    queue_capacity: 20
)");
  const auto loaded = liveness::loadServerConfig(path.string());
  CHECK_TRUE(loaded.has_value());
  const auto& config = *loaded;
  CHECK_EQ(config.allowed_agents.size(), 1U);
  CHECK_EQ(config.limits.max_group_concurrency, 8U);
  CHECK_EQ(config.webhooks.size(), 1U);
  CHECK_EQ(config.webhooks[0].max_attempts, 5U);
  CHECK_TRUE(config.webhooks[0].verify_tls);
  std::filesystem::remove_all(directory);
}


void unknownFieldRejected() {
  const auto directory = temporaryDirectory();
  const auto path = directory / "agent.yaml";
  write(path, R"(
agent_id: agent-one
server_address: "127.0.0.1:50051"
heartbeat_intervall_ms: 1000
tls: {ca_cert: ca.pem, certificate: agent.pem, private_key: agent.key}
groups: []
)");
  const auto loaded = liveness::loadAgentConfig(path.string());
  CHECK_TRUE(!loaded.has_value());
  CHECK_TRUE(loaded.error().message.find("heartbeat_intervall_ms") != std::string::npos);
  std::filesystem::remove_all(directory);
}

void ipv6TargetAndInvalidUrlValidation() {
  const auto directory = temporaryDirectory();
  const auto path = directory / "agent.yaml";
  write(path, R"(
agent_id: agent-one
server_address: "127.0.0.1:50051"
tls: {ca_cert: ca.pem, certificate: agent.pem, private_key: agent.key}
groups:
  - name: ipv6
    interval_ms: 1000
    concurrency: 1
    timeout_ms: 500
    targets:
      - {id: v6-http, type: https, url: "https://[::1]:8443/health"}
      - {id: v6-ping, type: ping, host: "::1"}
)");
  const auto loaded = liveness::loadAgentConfig(path.string());
  CHECK_TRUE(loaded.has_value());
  CHECK_EQ(loaded->groups[0].targets(0).url(), "https://[::1]:8443/health");
  CHECK_EQ(loaded->groups[0].targets(1).host(), "::1");

  write(path, R"(
agent_id: agent-one
server_address: "127.0.0.1:50051"
tls: {ca_cert: ca.pem, certificate: agent.pem, private_key: agent.key}
groups:
  - name: bad-url
    interval_ms: 1000
    concurrency: 1
    timeout_ms: 500
    targets:
      - {id: bad, type: http, url: "http://[::1/"}
)");
  const auto invalid = liveness::loadAgentConfig(path.string());
  CHECK_TRUE(!invalid.has_value());
  std::filesystem::remove_all(directory);
}

void duplicateAllowedAgentRejected() {
  const auto directory = temporaryDirectory();
  const auto path = directory / "server.yaml";
  write(path, R"(
listen_address: "127.0.0.1:50051"
allowed_agents: [agent-one, agent-one]
heartbeat_interval_ms: 1000
heartbeat_timeout_ms: 3000
tls: {ca_cert: ca.pem, certificate: server.pem, private_key: server.key}
)");
  const auto loaded = liveness::loadServerConfig(path.string());
  CHECK_TRUE(!loaded.has_value());
  CHECK_TRUE(loaded.error().message.find("duplicate allowed agent") != std::string::npos);
  std::filesystem::remove_all(directory);
}

void shortWebhookSecretRejected() {
  const auto directory = temporaryDirectory();
  const auto path = directory / "server.yaml";
  write(path, R"(
listen_address: "127.0.0.1:50051"
heartbeat_interval_ms: 1000
heartbeat_timeout_ms: 3000
tls: {ca_cert: ca.pem, certificate: server.pem, private_key: server.key}
webhooks:
  - url: https://hooks.example.com/liveness
    signing_secret: short
)");
  const auto loaded = liveness::loadServerConfig(path.string());
  CHECK_TRUE(!loaded.has_value());
  CHECK_TRUE(loaded.error().message.find("at least 16") != std::string::npos);
  std::filesystem::remove_all(directory);
}


void ipv6ServerAddresses() {
  const auto directory = temporaryDirectory();
  const auto path = directory / "server.yaml";
  write(path, R"(
listen_address: "[::1]:50051"
bind_address: "[::]:50051"
heartbeat_interval_ms: 1000
heartbeat_timeout_ms: 3000
tls: {ca_cert: ca.pem, certificate: server.pem, private_key: server.key}
)");
  const auto loaded = liveness::loadServerConfig(path.string());
  CHECK_TRUE(loaded.has_value());
  CHECK_EQ(loaded->listen_address, "[::1]:50051");
  CHECK_EQ(loaded->bind_address, "[::]:50051");

  write(path, R"(
listen_address: "::1:50051"
heartbeat_interval_ms: 1000
heartbeat_timeout_ms: 3000
tls: {ca_cert: ca.pem, certificate: server.pem, private_key: server.key}
)");
  const auto invalid = liveness::loadServerConfig(path.string());
  CHECK_TRUE(!invalid.has_value());
  CHECK_TRUE(invalid.error().message.find("brackets") != std::string::npos);
  std::filesystem::remove_all(directory);
}

}  // namespace


// failure_threshold is optional, defaults to 1, and survives parsing.
void failureThresholdParsed() {
  const auto directory = std::filesystem::temp_directory_path() / "liveness-config-threshold";
  std::filesystem::remove_all(directory);
  std::filesystem::create_directories(directory);
  const auto path = directory / "agent.yaml";
  write(path, R"(
agent_id: agent-one
server_address: 127.0.0.1:50051
tls:
  ca_cert: ca.pem
  certificate: agent.pem
  private_key: agent.key
groups:
  - name: flappy
    interval_ms: 60000
    concurrency: 2
    timeout_ms: 500
    failure_threshold: 3
    targets:
      - id: site
        type: https
        url: https://example.com/
  - name: strict
    interval_ms: 60000
    concurrency: 2
    timeout_ms: 500
    targets:
      - id: site
        type: https
        url: https://example.com/
)");
  const auto loaded = liveness::loadAgentConfig(path.string());
  CHECK_TRUE(loaded.has_value());
  CHECK_EQ(loaded->groups[0].failure_threshold(), 3U);
  // Unset keeps the historical "first failure is enough" behaviour.
  CHECK_EQ(loaded->groups[1].failure_threshold(), 1U);
  std::filesystem::remove_all(directory);
}

// An out-of-range threshold must be rejected rather than silently clamped.
void failureThresholdRangeValidated() {
  liveness::v1::Group good;
  good.set_name("web");
  good.set_interval_ms(1000);
  good.set_concurrency(1);
  good.set_timeout_ms(500);
  good.set_failure_threshold(liveness::kMaxFailureThreshold);
  auto* t1 = good.add_targets();
  t1->set_id("site");
  t1->set_type(liveness::v1::HTTPS);
  t1->set_url("https://example.com/");
  t1->set_timeout_ms(500);
  t1->set_expected_status_min(200);
  t1->set_expected_status_max(399);
  CHECK_TRUE(liveness::validateSnapshot({good}).empty());

  auto tooHigh = good;
  tooHigh.set_failure_threshold(liveness::kMaxFailureThreshold + 1);
  const auto issues = liveness::validateSnapshot({tooHigh});
  CHECK_EQ(issues.size(), 1U);
  CHECK_TRUE(issues[0].message.find("failure_threshold") != std::string::npos);

  // Zero is legal and means "unset"; the store treats it as 1.
  auto zero = good;
  zero.set_failure_threshold(0);
  CHECK_TRUE(liveness::validateSnapshot({zero}).empty());
}

int main() {
  return test::run({
      {"valid agent config", validAgentConfig},
      {"duplicate target rejected", duplicateTargetRejected},
      {"valid server config", validServerConfig},
      {"unknown field rejected", unknownFieldRejected},
      {"IPv6 target and invalid URL validation", ipv6TargetAndInvalidUrlValidation},
      {"duplicate allowed agent rejected", duplicateAllowedAgentRejected},
      {"short webhook secret rejected", shortWebhookSecretRejected},
      {"IPv6 server addresses", ipv6ServerAddresses},
      {"failure threshold parsed with default 1", failureThresholdParsed},
      {"failure threshold range validated", failureThresholdRangeValidated},
  });
}
