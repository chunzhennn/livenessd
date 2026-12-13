#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_set>
#include <vector>

#include "common/config.h"
#include "common/model.h"
#include "liveness.pb.h"

namespace liveness {

// Immutable copies returned by StateStore queries. Current health is UNKNOWN
// after a disconnect or configuration change; last_known_health is retained
// when a previously observed UP/DOWN value exists.
struct TargetStatus {
  std::string agent_id;
  std::string group_name;
  std::string target_id;
  Health health{Health::unknown};
  std::optional<Health> last_known_health;
  std::uint64_t group_revision{0};
  std::int64_t observed_at_unix_ms{0};
  std::int64_t updated_at_ms{0};
  std::optional<double> duration_ms;
  std::optional<std::string> error;
  // Consecutive failed probes since the last success, capped by the group's
  // failure_threshold when deciding DOWN.
  std::uint32_t consecutive_failures{0};
  v1::Target definition;
};

struct GroupStatus {
  std::string agent_id;
  std::string name;
  Health health{Health::unknown};
  std::optional<Health> last_known_health;
  std::uint64_t revision{0};
  std::int64_t updated_at_ms{0};
  v1::Group definition;
  std::vector<TargetStatus> targets;
};

struct AgentStatus {
  std::string agent_id;
  std::string session_id;
  bool online{false};
  std::uint64_t revision{0};
  bool has_snapshot{false};
  std::int64_t connected_at_ms{0};
  std::int64_t last_seen_ms{0};
  std::int64_t disconnected_at_ms{0};
  std::vector<GroupStatus> groups;
};

struct StateMutationResult {
  bool accepted{false};
  std::string error;
  std::vector<Event> events;
};

struct SnapshotResult {
  bool accepted{false};
  std::uint64_t revision{0};
  std::string error;
  std::vector<v1::GroupAck> group_acks;
  std::vector<Event> events;
};

struct ResultRejection {
  std::string result_id;
  std::string group_name;
  std::string target_id;
  std::string error;
};

struct ResultsResult {
  std::size_t accepted{0};
  std::size_t rejected{0};
  std::string error;
  std::vector<ResultRejection> rejections;
  std::vector<Event> events;
};

// Thread-safe, in-memory source of truth for current agent/group/target state.
// Every emitted Event is owned by the caller; StateStore never sends webhooks.
class StateStore {
 public:
  explicit StateStore(ServerLimits limits = {}, std::size_t result_dedup_capacity = 10000);

  // A new agent's first registration is ONLINE but deliberately emits no
  // agent.up. Re-registering the current online session only touches it.
  StateMutationResult RegisterAgent(const std::string& agent_id,
                                    const std::string& new_session_id,
                                    std::int64_t now_ms = 0);
  StateMutationResult Touch(const std::string& agent_id,
                            const std::string& session_id,
                            std::int64_t now_ms = 0);
  StateMutationResult Disconnect(const std::string& agent_id,
                                 const std::string& session_id,
                                 std::int64_t now_ms = 0);

  // A snapshot is validated and limited in full before any state is changed.
  // Replaying the current revision is an accepted no-op.
  SnapshotResult ApplySnapshot(const std::string& agent_id,
                               const std::string& session_id,
                               const v1::GroupSnapshot& snapshot,
                               std::int64_t now_ms = 0);

  // Results are independent: invalid/stale/duplicate entries are rejected
  // without preventing other entries in the batch from being applied.
  //
  // Group events are evaluated once, after the whole batch has been applied,
  // rather than after each individual result. A round of probes arrives as one
  // batch, so a group event must describe the round's complete outcome instead
  // of the state that happened to exist when the first failing target of the
  // batch was processed.
  ResultsResult ApplyResults(const std::string& agent_id,
                             const v1::ResultBatch& batch,
                             std::int64_t now_ms = 0);

  // Disconnects every ONLINE agent whose last_seen_ms is at least the supplied
  // timeout old. Returns agent.down followed by that agent's group.unknown
  // events. Agents are visited in deterministic agent_id order.
  std::vector<Event> CheckTimeouts(std::uint32_t heartbeat_timeout_ms,
                                   std::int64_t now_ms = 0);

  std::vector<AgentStatus> GetSnapshot() const;
  std::optional<AgentStatus> GetAgent(const std::string& agent_id) const;
  std::optional<GroupStatus> GetGroup(const std::string& agent_id,
                                      const std::string& group_name) const;
  std::optional<TargetStatus> GetTarget(const std::string& agent_id,
                                        const std::string& group_name,
                                        const std::string& target_id) const;

 private:
  struct TargetRecord {
    v1::Target definition;
    Health health{Health::unknown};
    std::optional<Health> last_known_health;
    std::int64_t observed_at_unix_ms{0};
    std::int64_t updated_at_ms{0};
    std::optional<double> duration_ms;
    std::optional<std::string> error;
    // Consecutive failures since the last success. An unbroken run must reach
    // the group's failure_threshold before the target reports DOWN; a single
    // success resets the counter. Reported in group events so a receiver can
    // see how close a still-UP target is to flipping.
    std::uint32_t consecutive_failures{0};
    // Set when a configuration update replaced this target's definition, so
    // the next group event can explain why the target reads UNKNOWN.
    bool reset_by_configuration{false};
  };

  struct GroupRecord {
    v1::Group definition;
    Health health{Health::unknown};
    std::optional<Health> last_known_health;
    std::int64_t updated_at_ms{0};
    std::map<std::string, TargetRecord> targets;
    // Distinguishes recovery from an offline/session UNKNOWN from the initial
    // or configuration-induced UNKNOWN, whose UNKNOWN->UP is intentionally
    // silent.
    bool recovered_from_unknown{false};
  };

  struct AgentRecord {
    std::string agent_id;
    std::string session_id;
    bool online{false};
    std::uint64_t revision{0};
    bool has_snapshot{false};
    std::int64_t connected_at_ms{0};
    std::int64_t last_seen_ms{0};
    std::int64_t disconnected_at_ms{0};
    std::map<std::string, GroupRecord> groups;
    std::unordered_set<std::string> seen_result_ids;
    std::deque<std::string> result_id_order;
  };

  static std::int64_t effectiveNow(std::int64_t now_ms);
  // Effective consecutive-failure threshold for a group; unset means 1.
  static std::uint32_t failureThreshold(const GroupRecord& group);
  static Health aggregateHealth(const GroupRecord& group);
  static std::vector<TargetState> collectTargetStates(const GroupRecord& group);
  static Event makeEvent(std::string type,
                         const AgentRecord& agent,
                         const std::optional<std::string>& group_name,
                         const std::optional<std::string>& target_id,
                         const std::string& old_state,
                         const std::string& new_state,
                         std::int64_t now_ms);
  // Group events additionally carry the per-target state behind the aggregate.
  static Event makeGroupEvent(std::string type,
                              const AgentRecord& agent,
                              const GroupRecord& group,
                              const std::string& old_state,
                              const std::string& new_state,
                              std::int64_t now_ms);

  // All methods below require the caller to hold mutex_ exclusively.
  void resetCurrentStateLocked(AgentRecord& agent, std::int64_t now_ms);
  std::vector<Event> disconnectLocked(AgentRecord& agent, std::int64_t now_ms);
  // Applies one result and returns the target-level event, if any. Group state
  // is not evaluated here; finishBatchLocked does that once per batch.
  std::optional<Event> applyResultLocked(AgentRecord& agent,
                                         const v1::ProbeResult& result,
                                         std::int64_t now_ms);
  // Recomputes aggregate health for the groups touched by a batch and emits one
  // event per group whose state changed.
  std::vector<Event> finishBatchLocked(AgentRecord& agent,
                                       const std::vector<v1::ProbeResult>& results,
                                       std::int64_t now_ms);
  void rememberResultLocked(AgentRecord& agent, const std::string& result_id);

  AgentStatus copyAgentLocked(const AgentRecord& agent) const;
  GroupStatus copyGroupLocked(const AgentRecord& agent,
                              const GroupRecord& group) const;
  TargetStatus copyTargetLocked(const AgentRecord& agent,
                                const GroupRecord& group,
                                const TargetRecord& target) const;

  ServerLimits limits_;
  std::size_t result_dedup_capacity_;
  mutable std::shared_mutex mutex_;
  std::map<std::string, AgentRecord> agents_;
};

}  // namespace liveness
