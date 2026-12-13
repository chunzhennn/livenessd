#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace liveness {

enum class Health { unknown, up, down };

const char* healthName(Health health);
std::int64_t unixTimeMs();
std::string newUuid();

// A single target's state at the moment an event was produced. Group-level
// events embed one of these per target so a receiver can tell *which* member
// went down (or is still sick) without issuing another query.
struct TargetState {
  std::string target_id;
  std::string health;                     // "UP" | "DOWN" | "UNKNOWN"
  std::optional<std::string> last_known;  // last observed UP/DOWN, if any
  std::int64_t observed_at_unix_ms{0};    // agent clock, 0 when never probed
  std::int64_t updated_at_ms{0};          // livenessd clock of last change
  std::optional<double> duration_ms;
  std::optional<std::string> error;
  // Only set when the target definition includes a URL (HTTP/HTTPS).
  std::optional<std::string> url;
  // Only set for PING targets.
  std::optional<std::string> host;
  // Consecutive failed probes since the last success. Exposed so a receiver
  // can tell a target that flapped once from one that is one probe away from
  // reaching the group's failure threshold.
  std::uint32_t consecutive_failures{0};
  // True when the target's definition changed in this snapshot, which resets
  // its current health to UNKNOWN until the agent reports again.
  bool reset_by_configuration{false};
};

struct Event {
  std::string id;
  std::string type;
  std::optional<std::string> agent_id;
  std::optional<std::string> group_name;
  std::optional<std::string> target_id;
  std::string old_state;
  std::string new_state;
  std::int64_t timestamp_ms{0};
  std::optional<double> duration_ms;
  std::optional<std::string> error;
  std::uint64_t group_revision{0};
  // Populated for group.down / group.recovered / group.unknown: the full
  // per-target state that produced the aggregate group state. Empty for
  // agent.*, server.* and target.* events.
  std::vector<TargetState> targets;

  std::string entityKey() const;
  std::string toJson() const;
};

}  // namespace liveness
