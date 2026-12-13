#include "common/config.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <fstream>
#include <limits>
#include <set>
#include <sstream>
#include <string_view>
#include <unordered_set>

#include <arpa/inet.h>
#include <netinet/in.h>

#include <yaml-cpp/yaml.h>

#include "common/url.h"
#include "common/validation.h"

namespace liveness {
namespace {

constexpr std::size_t kMaxTextFileBytes = 4 * 1024 * 1024;
constexpr std::uint32_t kMaxDurationMs = 7U * 24U * 60U * 60U * 1000U;
constexpr std::size_t kMaxResultBatchSize = 10000;

std::string joinPath(std::string_view prefix, std::string_view key) {
  return prefix.empty() ? std::string(key) : std::string(prefix) + "." + std::string(key);
}

void rejectUnknownKeys(const YAML::Node& node, std::string_view context,
                       std::initializer_list<std::string_view> allowed) {
  if (!node || !node.IsMap()) {
    throw std::runtime_error(std::string(context) + " must be a mapping");
  }
  std::unordered_set<std::string> known;
  for (const auto key : allowed) known.emplace(key);
  for (const auto& item : node) {
    const auto key = item.first.as<std::string>();
    if (!known.contains(key)) {
      throw std::runtime_error("unknown configuration key: " + joinPath(context, key));
    }
  }
}

template <typename T>
T scalar(const YAML::Node& parent, const char* key, T defaultValue) {
  const auto node = parent[key];
  return node ? node.as<T>() : defaultValue;
}

std::string requiredString(const YAML::Node& parent, const char* key) {
  const auto node = parent[key];
  if (!node || !node.IsScalar()) {
    throw std::runtime_error(std::string("missing required field: ") + key);
  }
  const auto value = node.as<std::string>();
  if (value.empty()) throw std::runtime_error(std::string("empty required field: ") + key);
  return value;
}

std::string lower(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return value;
}

TlsConfig parseTls(const YAML::Node& node) {
  if (!node) throw std::runtime_error("missing required tls section");
  rejectUnknownKeys(node, "tls", {"ca_cert", "certificate", "private_key"});
  TlsConfig tls;
  tls.ca_cert = requiredString(node, "ca_cert");
  tls.certificate = requiredString(node, "certificate");
  tls.private_key = requiredString(node, "private_key");
  return tls;
}

void validateServerAddress(const std::string& address) {
  const auto colon = address.rfind(':');
  if (colon == std::string::npos || colon == 0 || colon + 1 >= address.size()) {
    throw std::runtime_error("server_address must use host:port form");
  }
  const auto host = address.substr(0, colon);
  const auto port_text = address.substr(colon + 1);
  if (host.find_first_of(" \t\r\n") != std::string::npos) {
    throw std::runtime_error("server_address host contains whitespace");
  }
  if (host.find(':') != std::string::npos) {
    if (host.front() != '[' || host.back() != ']') {
      throw std::runtime_error("IPv6 server_address hosts must be enclosed in brackets");
    }
    const auto literal = host.substr(1, host.size() - 2);
    in6_addr address6{};
    if (::inet_pton(AF_INET6, literal.c_str(), &address6) != 1) {
      throw std::runtime_error("server_address has an invalid IPv6 host");
    }
  }
  unsigned int port = 0;
  const auto parsed = std::from_chars(port_text.data(), port_text.data() + port_text.size(), port);
  if (parsed.ec != std::errc{} || parsed.ptr != port_text.data() + port_text.size() ||
      port == 0 || port > 65535) {
    throw std::runtime_error("server_address has an invalid port");
  }
}

void validateTimeout(const char* name, std::uint32_t value, std::uint32_t maximum = 300000) {
  if (value == 0 || value > maximum) {
    throw std::runtime_error(std::string(name) + " must be between 1 and " +
                             std::to_string(maximum));
  }
}

v1::Group parseGroup(const YAML::Node& node, std::size_t index) {
  const std::string context = "groups[" + std::to_string(index) + "]";
  rejectUnknownKeys(node, context,
                    {"name", "interval_ms", "concurrency", "timeout_ms", "targets",
                     "failure_threshold"});
  v1::Group group;
  group.set_name(requiredString(node, "name"));
  group.set_interval_ms(scalar<std::uint32_t>(node, "interval_ms", 30000));
  group.set_concurrency(scalar<std::uint32_t>(node, "concurrency", 4));
  group.set_timeout_ms(scalar<std::uint32_t>(node, "timeout_ms", 5000));
  group.set_failure_threshold(scalar<std::uint32_t>(node, "failure_threshold", 1));
  const auto targets = node["targets"];
  if (!targets || !targets.IsSequence()) {
    throw std::runtime_error(context + ".targets must be a sequence");
  }
  std::size_t targetIndex = 0;
  for (const auto& targetNode : targets) {
    const std::string targetContext =
        context + ".targets[" + std::to_string(targetIndex++) + "]";
    rejectUnknownKeys(targetNode, targetContext,
                      {"id", "type", "url", "host", "timeout_ms", "expected_status_min",
                       "expected_status_max", "verify_tls"});
    auto* target = group.add_targets();
    target->set_id(requiredString(targetNode, "id"));
    const auto type = lower(requiredString(targetNode, "type"));
    if (type == "http") target->set_type(v1::HTTP);
    else if (type == "https") target->set_type(v1::HTTPS);
    else if (type == "ping") target->set_type(v1::PING);
    else throw std::runtime_error(targetContext + ": unknown target type: " + type);
    target->set_url(scalar<std::string>(targetNode, "url", ""));
    target->set_host(scalar<std::string>(targetNode, "host", ""));
    target->set_timeout_ms(scalar<std::uint32_t>(targetNode, "timeout_ms", group.timeout_ms()));
    target->set_expected_status_min(scalar<std::uint32_t>(targetNode, "expected_status_min", 200));
    target->set_expected_status_max(scalar<std::uint32_t>(targetNode, "expected_status_max", 399));
    target->set_verify_tls(scalar<bool>(targetNode, "verify_tls", true));

    if (target->type() == v1::HTTP || target->type() == v1::HTTPS) {
      if (!target->host().empty()) {
        throw std::runtime_error(targetContext + ": url target must not set host");
      }
      const auto parsed = parseHttpUrl(target->url());
      if (!parsed) throw std::runtime_error(targetContext + ": " + parsed.error().message);
      if (parsed->tls != (target->type() == v1::HTTPS)) {
        throw std::runtime_error(targetContext + ": url scheme does not match type");
      }
    } else {
      if (!target->url().empty()) {
        throw std::runtime_error(targetContext + ": ping target must not set url");
      }
    }
  }
  return group;
}

std::string formatIssues(const std::vector<ValidationIssue>& issues) {
  std::ostringstream message;
  message << "invalid group configuration:";
  for (const auto& issue : issues) message << "\n- " << issue.group_name << ": " << issue.message;
  return message.str();
}

AgentConfig parseAgentConfig(const std::string& path) {
  const auto text = readTextFile(path);
  if (!text) throw std::runtime_error(text.error().message);
  const auto root = YAML::Load(*text);
  rejectUnknownKeys(root, "",
                    {"agent_id", "server_address", "heartbeat_interval_ms",
                     "reconnect_initial_ms", "reconnect_max_ms", "result_batch_size",
                     "max_pending_results", "tls", "groups"});
  AgentConfig config;
  config.agent_id = requiredString(root, "agent_id");
  config.server_address = requiredString(root, "server_address");
  if (!validIdentifier(config.agent_id)) throw std::runtime_error("invalid agent_id");
  validateServerAddress(config.server_address);
  config.tls = parseTls(root["tls"]);
  config.heartbeat_interval_ms = scalar<std::uint32_t>(root, "heartbeat_interval_ms", 5000);
  config.reconnect_initial_ms = scalar<std::uint32_t>(root, "reconnect_initial_ms", 1000);
  config.reconnect_max_ms = scalar<std::uint32_t>(root, "reconnect_max_ms", 30000);
  config.result_batch_size = scalar<std::size_t>(root, "result_batch_size", 100);
  config.max_pending_results = scalar<std::size_t>(root, "max_pending_results", 10000);
  if (config.heartbeat_interval_ms < 100 || config.heartbeat_interval_ms > 3600000 ||
      config.reconnect_initial_ms == 0 || config.reconnect_initial_ms > kMaxDurationMs ||
      config.reconnect_max_ms < config.reconnect_initial_ms ||
      config.reconnect_max_ms > kMaxDurationMs ||
      config.result_batch_size == 0 || config.result_batch_size > kMaxResultBatchSize ||
      config.max_pending_results < config.result_batch_size ||
      config.max_pending_results > 1000000) {
    throw std::runtime_error("invalid heartbeat, reconnect, or result queue settings");
  }
  if (const auto groups = root["groups"]) {
    if (!groups.IsSequence()) throw std::runtime_error("groups must be a sequence");
    std::size_t index = 0;
    for (const auto& node : groups) config.groups.push_back(parseGroup(node, index++));
  }
  const auto issues = validateSnapshot(config.groups);
  if (!issues.empty()) throw std::runtime_error(formatIssues(issues));
  return config;
}

WebhookConfig parseWebhook(const YAML::Node& node, std::size_t index) {
  const std::string context = "webhooks[" + std::to_string(index) + "]";
  rejectUnknownKeys(node, context,
                    {"url", "signing_secret", "timeout_ms", "max_attempts",
                     "initial_backoff_ms", "max_backoff_ms", "queue_capacity", "verify_tls"});
  WebhookConfig hook;
  hook.url = requiredString(node, "url");
  const auto url = parseHttpUrl(hook.url);
  if (!url) throw std::runtime_error(context + ": " + url.error().message);
  hook.signing_secret = scalar<std::string>(node, "signing_secret", "");
  hook.timeout_ms = scalar<std::uint32_t>(node, "timeout_ms", 5000);
  hook.max_attempts = scalar<std::uint32_t>(node, "max_attempts", 5);
  hook.initial_backoff_ms = scalar<std::uint32_t>(node, "initial_backoff_ms", 500);
  hook.max_backoff_ms = scalar<std::uint32_t>(node, "max_backoff_ms", 30000);
  hook.queue_capacity = scalar<std::size_t>(node, "queue_capacity", 10000);
  hook.verify_tls = scalar<bool>(node, "verify_tls", true);
  validateTimeout("webhook timeout_ms", hook.timeout_ms);
  validateTimeout("webhook initial_backoff_ms", hook.initial_backoff_ms, kMaxDurationMs);
  validateTimeout("webhook max_backoff_ms", hook.max_backoff_ms, kMaxDurationMs);
  if (hook.max_attempts == 0 || hook.max_attempts > 100 ||
      hook.queue_capacity == 0 || hook.queue_capacity > 1000000 ||
      hook.max_backoff_ms < hook.initial_backoff_ms) {
    throw std::runtime_error(context + ": invalid retry or queue settings");
  }
  if (!hook.signing_secret.empty() && hook.signing_secret.size() < 16) {
    throw std::runtime_error(context + ": signing_secret must be at least 16 characters");
  }
  return hook;
}

ServerConfig parseServerConfig(const std::string& path) {
  const auto text = readTextFile(path);
  if (!text) throw std::runtime_error(text.error().message);
  const auto root = YAML::Load(*text);
  rejectUnknownKeys(root, "",
                    {"listen_address", "bind_address", "tls", "allowed_agents",
                     "heartbeat_interval_ms", "heartbeat_timeout_ms", "limits", "webhooks"});
  ServerConfig config;
  config.listen_address = scalar<std::string>(root, "listen_address", "0.0.0.0:50051");
  validateServerAddress(config.listen_address);
  config.bind_address = scalar<std::string>(root, "bind_address", config.listen_address);
  validateServerAddress(config.bind_address);
  config.tls = parseTls(root["tls"]);
  config.heartbeat_interval_ms = scalar<std::uint32_t>(root, "heartbeat_interval_ms", 5000);
  config.heartbeat_timeout_ms = scalar<std::uint32_t>(root, "heartbeat_timeout_ms", 15000);
  if (config.heartbeat_interval_ms < 100 || config.heartbeat_interval_ms > 3600000 ||
      config.heartbeat_timeout_ms < config.heartbeat_interval_ms * 2 ||
      config.heartbeat_timeout_ms > kMaxDurationMs) {
    throw std::runtime_error("invalid heartbeat interval/timeout settings");
  }
  if (const auto agents = root["allowed_agents"]) {
    if (!agents.IsSequence()) throw std::runtime_error("allowed_agents must be a sequence");
    std::set<std::string> seen;
    for (const auto& agent : agents) {
      auto id = agent.as<std::string>();
      if (!validIdentifier(id)) throw std::runtime_error("invalid allowed agent id: " + id);
      if (!seen.insert(id).second) {
        throw std::runtime_error("duplicate allowed agent id: " + id);
      }
      config.allowed_agents.push_back(std::move(id));
    }
  }
  if (const auto limits = root["limits"]) {
    rejectUnknownKeys(limits, "limits",
                      {"max_groups_per_agent", "max_targets_per_group",
                       "max_group_concurrency"});
    config.limits.max_groups_per_agent = scalar<std::size_t>(limits, "max_groups_per_agent", 1000);
    config.limits.max_targets_per_group = scalar<std::size_t>(limits, "max_targets_per_group", 10000);
    config.limits.max_group_concurrency = scalar<std::size_t>(limits, "max_group_concurrency", 256);
    if (config.limits.max_groups_per_agent == 0 || config.limits.max_groups_per_agent > 100000 ||
        config.limits.max_targets_per_group == 0 || config.limits.max_targets_per_group > 1000000 ||
        config.limits.max_group_concurrency == 0 || config.limits.max_group_concurrency > 1024) {
      throw std::runtime_error("invalid server limits");
    }
  }
  if (const auto hooks = root["webhooks"]) {
    if (!hooks.IsSequence()) throw std::runtime_error("webhooks must be a sequence");
    std::size_t index = 0;
    for (const auto& node : hooks) config.webhooks.push_back(parseWebhook(node, index++));
  }
  return config;
}

}  // namespace

Result<std::string> readTextFile(const std::string& path) {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return fail<std::string>(ErrorCode::invalid_argument, "cannot open file: " + path);
  }
  input.seekg(0, std::ios::end);
  const auto length = input.tellg();
  if (length < 0 || static_cast<std::uintmax_t>(length) > kMaxTextFileBytes) {
    return fail<std::string>(ErrorCode::invalid_argument,
                             "file is empty or too large: " + path);
  }
  input.seekg(0, std::ios::beg);
  std::string data(static_cast<std::size_t>(length), '\0');
  input.read(data.data(), length);
  if (!input) {
    return fail<std::string>(ErrorCode::invalid_argument, "cannot read file: " + path);
  }
  return data;
}

Result<AgentConfig> loadAgentConfig(const std::string& path) {
  try {
    return parseAgentConfig(path);
  } catch (const std::exception& error) {
    return fail<AgentConfig>(ErrorCode::invalid_argument,
                             "cannot parse agent config " + path + ": " + error.what());
  }
}

Result<ServerConfig> loadServerConfig(const std::string& path) {
  try {
    return parseServerConfig(path);
  } catch (const std::exception& error) {
    return fail<ServerConfig>(ErrorCode::invalid_argument,
                              "cannot parse server config " + path + ": " + error.what());
  }
}

}  // namespace liveness
