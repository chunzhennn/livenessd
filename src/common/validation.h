#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "liveness.pb.h"

namespace liveness {

// Upper bound for Group.failure_threshold. At a one-minute interval the largest
// value already delays a DOWN by over an hour, so this stays far below anything
// that could hide a real outage.
inline constexpr std::uint32_t kMaxFailureThreshold = 100;

struct ValidationIssue {
  std::string group_name;
  std::string message;
};

bool validIdentifier(const std::string& value);
std::vector<ValidationIssue> validateSnapshot(const std::vector<v1::Group>& groups);
std::vector<ValidationIssue> validateGroup(const v1::Group& group);
bool sameTargetDefinition(const v1::Target& left, const v1::Target& right);
bool sameGroupDefinition(const v1::Group& left, const v1::Group& right);

}  // namespace liveness
