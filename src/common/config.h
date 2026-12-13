#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "common/error.h"
#include "liveness.pb.h"

namespace liveness {

struct TlsConfig {
  std::string ca_cert;
  std::string certificate;
  std::string private_key;
};

struct WebhookConfig {
  std::string url;
  std::string signing_secret;
  std::uint32_t timeout_ms{5000};
  std::uint32_t max_attempts{5};
  std::uint32_t initial_backoff_ms{500};
  std::uint32_t max_backoff_ms{30000};
  std::size_t queue_capacity{10000};
  bool verify_tls{true};
};

struct AgentConfig {
  std::string agent_id;
  std::string server_address;
  TlsConfig tls;
  std::uint32_t heartbeat_interval_ms{5000};
  std::uint32_t reconnect_initial_ms{1000};
  std::uint32_t reconnect_max_ms{30000};
  std::size_t result_batch_size{100};
  std::size_t max_pending_results{10000};
  std::vector<v1::Group> groups;
};

struct ServerLimits {
  std::size_t max_groups_per_agent{1000};
  std::size_t max_targets_per_group{10000};
  std::size_t max_group_concurrency{256};
};

struct ServerConfig {
  std::string listen_address{"0.0.0.0:50051"};
  // Optional gRPC bind address. Defaults to listen_address.
  std::string bind_address;
  TlsConfig tls;
  std::vector<std::string> allowed_agents;
  std::uint32_t heartbeat_interval_ms{5000};
  std::uint32_t heartbeat_timeout_ms{15000};
  ServerLimits limits;
  std::vector<WebhookConfig> webhooks;
};

Result<AgentConfig> loadAgentConfig(const std::string& path);
Result<ServerConfig> loadServerConfig(const std::string& path);
Result<std::string> readTextFile(const std::string& path);

}  // namespace liveness
