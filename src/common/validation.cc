#include "common/validation.h"

#include <algorithm>
#include <cctype>
#include <set>

namespace liveness {

bool validIdentifier(const std::string& value) {
  if (value.empty() || value.size() > 64) return false;
  const auto allowed = [](unsigned char c) {
    return std::isalnum(c) != 0 || c == '_' || c == '-' || c == '.';
  };
  return std::isalnum(static_cast<unsigned char>(value.front())) != 0 &&
         std::all_of(value.begin(), value.end(), allowed);
}

std::vector<ValidationIssue> validateGroup(const v1::Group& group) {
  std::vector<ValidationIssue> issues;
  const auto add = [&](std::string message) {
    issues.push_back({group.name(), std::move(message)});
  };
  if (!validIdentifier(group.name())) add("name must match [A-Za-z0-9][A-Za-z0-9_.-]{0,63}");
  if (group.interval_ms() < 10 || group.interval_ms() > 86400000) {
    add("interval_ms must be between 10 and 86400000");
  }
  if (group.concurrency() == 0 || group.concurrency() > 1024) {
    add("concurrency must be between 1 and 1024");
  }
  if (group.timeout_ms() == 0 || group.timeout_ms() > 300000) {
    add("timeout_ms must be between 1 and 300000");
  }
  if (group.failure_threshold() > kMaxFailureThreshold) {
    add("failure_threshold must be between 0 and " +
        std::to_string(kMaxFailureThreshold));
  }
  if (group.targets().empty()) add("at least one target is required");
  if (group.targets().size() > 10000) add("too many targets");

  std::set<std::string> ids;
  for (const auto& target : group.targets()) {
    const std::string prefix = "target " + target.id() + ": ";
    if (!validIdentifier(target.id())) add(prefix + "invalid id");
    if (!ids.insert(target.id()).second) add(prefix + "duplicate id");
    if (target.timeout_ms() == 0 || target.timeout_ms() > 300000) {
      add(prefix + "timeout_ms must be between 1 and 300000");
    }
    switch (target.type()) {
      case v1::HTTP:
      case v1::HTTPS: {
        const auto expected = target.type() == v1::HTTP ? "http://" : "https://";
        if (target.url().rfind(expected, 0) != 0) add(prefix + "url scheme does not match type");
        if (target.url().size() > 4096) add(prefix + "url is too long");
        if (target.expected_status_min() < 100 || target.expected_status_max() > 599 ||
            target.expected_status_min() > target.expected_status_max()) {
          add(prefix + "invalid expected status range");
        }
        break;
      }
      case v1::PING:
        if (target.host().empty() || target.host().size() > 253 || target.host().find_first_of(" \t\r\n") != std::string::npos) {
          add(prefix + "invalid host");
        }
        break;
      default:
        add(prefix + "type must be HTTP, HTTPS, or PING");
        break;
    }
  }
  return issues;
}

std::vector<ValidationIssue> validateSnapshot(const std::vector<v1::Group>& groups) {
  std::vector<ValidationIssue> issues;
  std::set<std::string> names;
  for (const auto& group : groups) {
    if (!names.insert(group.name()).second) {
      issues.push_back({group.name(), "duplicate group name"});
    }
    auto groupIssues = validateGroup(group);
    issues.insert(issues.end(), groupIssues.begin(), groupIssues.end());
  }
  return issues;
}

bool sameTargetDefinition(const v1::Target& left, const v1::Target& right) {
  return left.SerializeAsString() == right.SerializeAsString();
}

bool sameGroupDefinition(const v1::Group& left, const v1::Group& right) {
  return left.SerializeAsString() == right.SerializeAsString();
}

}  // namespace liveness
