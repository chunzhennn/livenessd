#include "server/state_store.h"

#include <algorithm>
#include <iterator>
#include <limits>
#include <mutex>
#include <sstream>
#include <utility>

#include "common/validation.h"

namespace liveness {
namespace {

std::string joinMessages(const std::vector<std::string>& messages) {
  std::ostringstream out;
  for (std::size_t i = 0; i < messages.size(); ++i) {
    if (i != 0) out << "; ";
    out << messages[i];
  }
  return out.str();
}

v1::GroupAck makeGroupAck(const std::string& name, bool accepted, std::string error = {}) {
  v1::GroupAck ack;
  ack.set_group_name(name);
  ack.set_accepted(accepted);
  if (!error.empty()) ack.set_error(std::move(error));
  return ack;
}

std::vector<v1::GroupAck> rejectedAcks(const v1::GroupSnapshot& snapshot,
                                       const std::string& error) {
  std::vector<v1::GroupAck> acks;
  acks.reserve(static_cast<std::size_t>(snapshot.groups_size()));
  for (const auto& group : snapshot.groups()) {
    acks.push_back(makeGroupAck(group.name(), false, error));
  }
  return acks;
}

}  // namespace

StateStore::StateStore(ServerLimits limits, std::size_t result_dedup_capacity)
    : limits_(limits), result_dedup_capacity_(std::max<std::size_t>(1, result_dedup_capacity)) {}

std::int64_t StateStore::effectiveNow(std::int64_t now_ms) {
  return now_ms == 0 ? unixTimeMs() : now_ms;
}

StateMutationResult StateStore::RegisterAgent(const std::string& agent_id,
                                               const std::string& new_session_id,
                                               std::int64_t now_ms) {
  if (!validIdentifier(agent_id)) return {false, "invalid agent_id", {}};
  if (!validIdentifier(new_session_id)) return {false, "invalid session_id", {}};

  now_ms = effectiveNow(now_ms);
  std::unique_lock lock(mutex_);
  auto it = agents_.find(agent_id);
  if (it == agents_.end()) {
    AgentRecord agent;
    agent.agent_id = agent_id;
    agent.session_id = new_session_id;
    agent.online = true;
    agent.connected_at_ms = now_ms;
    agent.last_seen_ms = now_ms;
    agents_.emplace(agent_id, std::move(agent));
    return {true, {}, {}};
  }

  auto& agent = it->second;
  if (agent.online && agent.session_id == new_session_id) {
    agent.last_seen_ms = now_ms;
    return {true, {}, {}};
  }

  const bool was_online = agent.online;
  resetCurrentStateLocked(agent, now_ms);
  agent.session_id = new_session_id;
  agent.online = true;
  agent.connected_at_ms = now_ms;
  agent.last_seen_ms = now_ms;
  agent.disconnected_at_ms = 0;
  agent.seen_result_ids.clear();
  agent.result_id_order.clear();
  // A reconnect always starts a fresh revision namespace. The agent restarts
  // its revision counter at 1, so keeping the previous session's revision would
  // make the new snapshot look like a same-revision replay and silently discard
  // every configuration change made while the agent was down.
  agent.has_snapshot = false;
  agent.revision = 0;

  StateMutationResult result;
  result.accepted = true;
  if (!was_online) {
    result.events.push_back(makeEvent("agent.up", agent, std::nullopt, std::nullopt,
                                      "OFFLINE", "ONLINE", now_ms));
  }
  return result;
}

StateMutationResult StateStore::Touch(const std::string& agent_id,
                                      const std::string& session_id,
                                      std::int64_t now_ms) {
  now_ms = effectiveNow(now_ms);
  std::unique_lock lock(mutex_);
  const auto it = agents_.find(agent_id);
  if (it == agents_.end()) return {false, "unknown agent", {}};
  auto& agent = it->second;
  if (session_id != agent.session_id) return {false, "stale session_id", {}};
  if (!agent.online) return {false, "agent is offline", {}};
  agent.last_seen_ms = now_ms;
  return {true, {}, {}};
}

StateMutationResult StateStore::Disconnect(const std::string& agent_id,
                                           const std::string& session_id,
                                           std::int64_t now_ms) {
  now_ms = effectiveNow(now_ms);
  std::unique_lock lock(mutex_);
  const auto it = agents_.find(agent_id);
  if (it == agents_.end()) return {false, "unknown agent", {}};
  auto& agent = it->second;
  if (session_id != agent.session_id) return {false, "stale session_id", {}};
  if (!agent.online) return {false, "agent is already offline", {}};
  return {true, {}, disconnectLocked(agent, now_ms)};
}

SnapshotResult StateStore::ApplySnapshot(const std::string& agent_id,
                                         const std::string& session_id,
                                         const v1::GroupSnapshot& snapshot,
                                         std::int64_t now_ms) {
  SnapshotResult result;
  result.revision = snapshot.revision();

  std::unique_lock lock(mutex_);
  const auto agentIt = agents_.find(agent_id);
  if (agentIt == agents_.end()) {
    result.error = "unknown agent";
    result.group_acks = rejectedAcks(snapshot, result.error);
    return result;
  }
  auto& agent = agentIt->second;
  if (session_id != agent.session_id) {
    result.error = "stale session_id";
    result.group_acks = rejectedAcks(snapshot, result.error);
    return result;
  }
  if (!agent.online) {
    result.error = "agent is offline";
    result.group_acks = rejectedAcks(snapshot, result.error);
    return result;
  }
  if (agent.has_snapshot && snapshot.revision() < agent.revision) {
    result.error = "stale snapshot revision";
    result.group_acks = rejectedAcks(snapshot, result.error);
    return result;
  }
  if (agent.has_snapshot && snapshot.revision() == agent.revision) {
    agent.last_seen_ms = effectiveNow(now_ms);
    result.accepted = true;
    result.group_acks.reserve(static_cast<std::size_t>(snapshot.groups_size()));
    for (const auto& group : snapshot.groups()) {
      result.group_acks.push_back(makeGroupAck(group.name(), true));
    }
    return result;
  }

  std::map<std::string, std::vector<std::string>> groupErrors;
  const std::vector<v1::Group> groups(snapshot.groups().begin(), snapshot.groups().end());
  for (const auto& issue : validateSnapshot(groups)) {
    groupErrors[issue.group_name].push_back(issue.message);
  }
  if (groups.size() > limits_.max_groups_per_agent) {
    result.error = "too many groups in snapshot";
  }
  for (const auto& group : groups) {
    if (static_cast<std::size_t>(group.targets_size()) > limits_.max_targets_per_group) {
      groupErrors[group.name()].push_back("too many targets for server limit");
    }
    if (static_cast<std::size_t>(group.concurrency()) > limits_.max_group_concurrency) {
      groupErrors[group.name()].push_back("concurrency exceeds server limit");
    }
  }
  if (!groupErrors.empty() || !result.error.empty()) {
    if (result.error.empty()) result.error = "snapshot validation failed";
    result.group_acks.reserve(static_cast<std::size_t>(snapshot.groups_size()));
    for (const auto& group : snapshot.groups()) {
      const auto errors = groupErrors.find(group.name());
      const std::string error = errors == groupErrors.end()
                                    ? "snapshot rejected atomically; no groups applied"
                                    : joinMessages(errors->second);
      result.group_acks.push_back(makeGroupAck(group.name(), false, error));
    }
    return result;
  }

  now_ms = effectiveNow(now_ms);
  agent.last_seen_ms = now_ms;
  std::map<std::string, GroupRecord> updatedGroups;
  for (const auto& definition : groups) {
    GroupRecord updated;
    updated.definition = definition;
    updated.updated_at_ms = now_ms;

    const auto oldGroupIt = agent.groups.find(definition.name());
    const GroupRecord* oldGroup = oldGroupIt == agent.groups.end() ? nullptr : &oldGroupIt->second;
    if (oldGroup != nullptr) {
      updated.last_known_health = oldGroup->last_known_health;
      updated.recovered_from_unknown = oldGroup->recovered_from_unknown;
    }

    for (const auto& targetDefinition : definition.targets()) {
      TargetRecord target;
      target.definition = targetDefinition;
      target.updated_at_ms = now_ms;
      if (oldGroup != nullptr) {
        const auto oldTargetIt = oldGroup->targets.find(targetDefinition.id());
        if (oldTargetIt != oldGroup->targets.end() &&
            sameTargetDefinition(oldTargetIt->second.definition, targetDefinition)) {
          target = oldTargetIt->second;
          target.definition = targetDefinition;
          target.reset_by_configuration = false;
        } else {
          // New or redefined target: health restarts at UNKNOWN, and the flag
          // tells a later group event that this is a config reset rather than
          // an actual probe result.
          target.reset_by_configuration = true;
        }
      }
      updated.targets.emplace(targetDefinition.id(), std::move(target));
    }

    updated.health = aggregateHealth(updated);
    if (updated.health == Health::unknown) {
      // Preserve the offline/session recovery marker. A configuration update
      // of a previously healthy group starts from false, so UNKNOWN->UP after
      // that change remains silent as documented.
      updated.recovered_from_unknown = oldGroup != nullptr &&
                                       oldGroup->recovered_from_unknown;
    } else {
      updated.last_known_health = updated.health;
      updated.recovered_from_unknown = false;
    }
    updatedGroups.emplace(definition.name(), std::move(updated));
  }

  agent.groups = std::move(updatedGroups);
  agent.revision = snapshot.revision();
  agent.has_snapshot = true;

  result.accepted = true;
  result.group_acks.reserve(static_cast<std::size_t>(snapshot.groups_size()));
  for (const auto& group : snapshot.groups()) {
    result.group_acks.push_back(makeGroupAck(group.name(), true));
  }
  return result;
}

ResultsResult StateStore::ApplyResults(const std::string& agent_id,
                                       const v1::ResultBatch& batch,
                                       std::int64_t now_ms) {
  ResultsResult result;
  std::unique_lock lock(mutex_);
  const auto agentIt = agents_.find(agent_id);

  const auto rejectAll = [&](const std::string& error) {
    result.error = error;
    result.rejected = static_cast<std::size_t>(batch.results_size());
    result.rejections.reserve(result.rejected);
    for (const auto& probe : batch.results()) {
      result.rejections.push_back({probe.result_id(), probe.group_name(), probe.target_id(), error});
    }
  };

  if (agentIt == agents_.end()) {
    rejectAll("unknown agent");
    return result;
  }
  auto& agent = agentIt->second;
  if (batch.session_id() != agent.session_id) {
    rejectAll("stale session_id");
    return result;
  }
  if (!agent.online) {
    rejectAll("agent is offline");
    return result;
  }

  now_ms = effectiveNow(now_ms);
  agent.last_seen_ms = now_ms;
  std::vector<v1::ProbeResult> applied;
  applied.reserve(static_cast<std::size_t>(batch.results_size()));
  for (const auto& probe : batch.results()) {
    const auto reject = [&](const std::string& error) {
      ++result.rejected;
      result.rejections.push_back({probe.result_id(), probe.group_name(), probe.target_id(), error});
    };

    if (probe.result_id().empty()) {
      reject("result_id is required");
      continue;
    }
    if (agent.seen_result_ids.find(probe.result_id()) != agent.seen_result_ids.end()) {
      reject("duplicate result_id");
      continue;
    }
    const auto groupIt = agent.groups.find(probe.group_name());
    if (groupIt == agent.groups.end()) {
      reject("unknown group");
      continue;
    }
    if (probe.group_revision() != agent.revision) {
      reject("stale group_revision");
      continue;
    }
    const auto targetIt = groupIt->second.targets.find(probe.target_id());
    if (targetIt == groupIt->second.targets.end()) {
      reject("unknown target");
      continue;
    }

    if (auto event = applyResultLocked(agent, probe, now_ms)) {
      result.events.push_back(std::move(*event));
    }
    applied.push_back(probe);
    rememberResultLocked(agent, probe.result_id());
    ++result.accepted;
  }

  // Group state is aggregated only now, with the whole batch applied, so the
  // per-target snapshot embedded in a group event describes the round's final
  // outcome instead of the partially applied state seen mid-batch.
  auto groupEvents = finishBatchLocked(agent, applied, now_ms);
  result.events.insert(result.events.end(), std::make_move_iterator(groupEvents.begin()),
                       std::make_move_iterator(groupEvents.end()));
  return result;
}

std::vector<Event> StateStore::CheckTimeouts(std::uint32_t heartbeat_timeout_ms,
                                              std::int64_t now_ms) {
  now_ms = effectiveNow(now_ms);
  std::vector<Event> events;
  std::unique_lock lock(mutex_);
  for (auto& [agent_id, agent] : agents_) {
    (void)agent_id;
    if (!agent.online || now_ms < agent.last_seen_ms) continue;
    const auto elapsed = static_cast<std::uint64_t>(now_ms - agent.last_seen_ms);
    if (elapsed >= heartbeat_timeout_ms) {
      auto agentEvents = disconnectLocked(agent, now_ms);
      events.insert(events.end(), std::make_move_iterator(agentEvents.begin()),
                    std::make_move_iterator(agentEvents.end()));
    }
  }
  return events;
}

std::vector<AgentStatus> StateStore::GetSnapshot() const {
  std::shared_lock lock(mutex_);
  std::vector<AgentStatus> snapshot;
  snapshot.reserve(agents_.size());
  for (const auto& [agent_id, agent] : agents_) {
    (void)agent_id;
    snapshot.push_back(copyAgentLocked(agent));
  }
  return snapshot;
}

std::optional<AgentStatus> StateStore::GetAgent(const std::string& agent_id) const {
  std::shared_lock lock(mutex_);
  const auto it = agents_.find(agent_id);
  if (it == agents_.end()) return std::nullopt;
  return copyAgentLocked(it->second);
}

std::optional<GroupStatus> StateStore::GetGroup(const std::string& agent_id,
                                                const std::string& group_name) const {
  std::shared_lock lock(mutex_);
  const auto agentIt = agents_.find(agent_id);
  if (agentIt == agents_.end()) return std::nullopt;
  const auto groupIt = agentIt->second.groups.find(group_name);
  if (groupIt == agentIt->second.groups.end()) return std::nullopt;
  return copyGroupLocked(agentIt->second, groupIt->second);
}

std::optional<TargetStatus> StateStore::GetTarget(const std::string& agent_id,
                                                  const std::string& group_name,
                                                  const std::string& target_id) const {
  std::shared_lock lock(mutex_);
  const auto agentIt = agents_.find(agent_id);
  if (agentIt == agents_.end()) return std::nullopt;
  const auto groupIt = agentIt->second.groups.find(group_name);
  if (groupIt == agentIt->second.groups.end()) return std::nullopt;
  const auto targetIt = groupIt->second.targets.find(target_id);
  if (targetIt == groupIt->second.targets.end()) return std::nullopt;
  return copyTargetLocked(agentIt->second, groupIt->second, targetIt->second);
}

std::uint32_t StateStore::failureThreshold(const GroupRecord& group) {
  // proto3 leaves the field at 0 when unset, which must behave like the old
  // "first failure is enough" rule rather than requiring zero failures.
  const std::uint32_t configured = group.definition.failure_threshold();
  return configured == 0 ? 1U : configured;
}

Health StateStore::aggregateHealth(const GroupRecord& group) {
  Health aggregate = Health::up;
  for (const auto& [target_id, target] : group.targets) {
    (void)target_id;
    if (target.health == Health::down) return Health::down;
    if (target.health == Health::unknown) aggregate = Health::unknown;
  }
  return aggregate;
}

Event StateStore::makeEvent(std::string type,
                            const AgentRecord& agent,
                            const std::optional<std::string>& group_name,
                            const std::optional<std::string>& target_id,
                            const std::string& old_state,
                            const std::string& new_state,
                            std::int64_t now_ms) {
  Event event;
  event.id = newUuid();
  event.type = std::move(type);
  event.agent_id = agent.agent_id;
  event.group_name = group_name;
  event.target_id = target_id;
  event.old_state = old_state;
  event.new_state = new_state;
  event.timestamp_ms = now_ms;
  event.group_revision = agent.revision;
  return event;
}

Event StateStore::makeGroupEvent(std::string type,
                                 const AgentRecord& agent,
                                 const GroupRecord& group,
                                 const std::string& old_state,
                                 const std::string& new_state,
                                 std::int64_t now_ms) {
  Event event = makeEvent(std::move(type), agent, group.definition.name(), std::nullopt,
                          old_state, new_state, now_ms);
  event.targets = collectTargetStates(group);
  return event;
}

std::vector<TargetState> StateStore::collectTargetStates(const GroupRecord& group) {
  std::vector<TargetState> states;
  states.reserve(group.targets.size());
  for (const auto& [target_id, target] : group.targets) {
    (void)target_id;
    TargetState state;
    state.target_id = target.definition.id();
    state.health = healthName(target.health);
    if (target.last_known_health) state.last_known = healthName(*target.last_known_health);
    state.observed_at_unix_ms = target.observed_at_unix_ms;
    state.updated_at_ms = target.updated_at_ms;
    if (target.duration_ms) state.duration_ms = target.duration_ms;
    if (target.error && !target.error->empty()) state.error = target.error;
    switch (target.definition.type()) {
      case v1::HTTP:
      case v1::HTTPS:
        if (!target.definition.url().empty()) state.url = target.definition.url();
        break;
      case v1::PING:
        if (!target.definition.host().empty()) state.host = target.definition.host();
        break;
      default:
        break;
    }
    state.consecutive_failures = target.consecutive_failures;
    state.reset_by_configuration = target.reset_by_configuration;
    states.push_back(std::move(state));
  }
  return states;
}

void StateStore::resetCurrentStateLocked(AgentRecord& agent, std::int64_t now_ms) {
  for (auto& [group_name, group] : agent.groups) {
    (void)group_name;
    if (group.health != Health::unknown) group.last_known_health = group.health;
    group.health = Health::unknown;
    group.updated_at_ms = now_ms;
    group.recovered_from_unknown = true;
    for (auto& [target_id, target] : group.targets) {
      (void)target_id;
      if (target.health != Health::unknown) target.last_known_health = target.health;
      target.health = Health::unknown;
      target.updated_at_ms = now_ms;
      target.reset_by_configuration = false;
      // Current health restarts from UNKNOWN, so the failure run must restart
      // too; otherwise a stale count could report DOWN on the first probe of a
      // fresh session.
      target.consecutive_failures = 0;
    }
  }
}

std::vector<Event> StateStore::disconnectLocked(AgentRecord& agent, std::int64_t now_ms) {
  std::vector<Event> events;
  events.push_back(makeEvent("agent.down", agent, std::nullopt, std::nullopt,
                             "ONLINE", "OFFLINE", now_ms));
  agent.online = false;
  agent.disconnected_at_ms = now_ms;

  for (auto& [group_name, group] : agent.groups) {
    const Health oldHealth = group.health;
    if (oldHealth != Health::unknown) group.last_known_health = oldHealth;
    group.health = Health::unknown;
    group.updated_at_ms = now_ms;
    group.recovered_from_unknown = true;
    for (auto& [target_id, target] : group.targets) {
      (void)target_id;
      if (target.health != Health::unknown) target.last_known_health = target.health;
      target.health = Health::unknown;
      target.updated_at_ms = now_ms;
      target.reset_by_configuration = false;
      target.consecutive_failures = 0;
    }
    // The snapshot is taken after the reset above, so targets report UNKNOWN
    // with last_known_health retaining what was last observed: receivers can
    // still see which members were healthy before the agent went away.
    events.push_back(makeGroupEvent("group.unknown", agent, group,
                                    healthName(oldHealth), healthName(Health::unknown), now_ms));
  }
  return events;
}

std::optional<Event> StateStore::applyResultLocked(AgentRecord& agent,
                                                  const v1::ProbeResult& probe,
                                                  std::int64_t now_ms) {
  auto& group = agent.groups.at(probe.group_name());
  auto& target = group.targets.at(probe.target_id());
  const Health oldTargetHealth = target.health;

  // A single failure is often just link jitter, so an unbroken run must reach
  // the group's threshold before the target is called DOWN. Recovery is
  // immediate: the first success clears the run and reports UP again, which
  // keeps "slow to alarm, quick to clear" behaviour.
  Health newTargetHealth;
  if (probe.up()) {
    target.consecutive_failures = 0;
    newTargetHealth = Health::up;
  } else {
    if (target.consecutive_failures < std::numeric_limits<std::uint32_t>::max()) {
      ++target.consecutive_failures;
    }
    const std::uint32_t threshold = failureThreshold(group);
    // Below the threshold the previous verdict stands (UNKNOWN on a target that
    // has never succeeded), so a flapping target does not emit an event per
    // failed probe.
    newTargetHealth = target.consecutive_failures >= threshold ? Health::down : oldTargetHealth;
  }

  target.health = newTargetHealth;
  target.observed_at_unix_ms = probe.observed_at_unix_ms();
  target.updated_at_ms = now_ms;
  target.duration_ms = probe.duration_ms();
  target.error = probe.error();
  target.reset_by_configuration = false;
  if (newTargetHealth != Health::unknown) target.last_known_health = newTargetHealth;

  if (oldTargetHealth == Health::unknown || oldTargetHealth == newTargetHealth) {
    return std::nullopt;
  }
  Event event = makeEvent(newTargetHealth == Health::down ? "target.down" : "target.recovered",
                          agent, probe.group_name(), probe.target_id(),
                          healthName(oldTargetHealth), healthName(newTargetHealth), now_ms);
  event.duration_ms = probe.duration_ms();
  event.error = probe.error();
  return event;
}

std::vector<Event> StateStore::finishBatchLocked(AgentRecord& agent,
                                                 const std::vector<v1::ProbeResult>& results,
                                                 std::int64_t now_ms) {
  // A batch carries one round of probes, so every group it touches is examined
  // exactly once, after all of the batch's results have landed. Evaluating per
  // result would emit a group event describing the moment the first failing
  // target of the round was processed, leaving the rest of the round at their
  // previous state (often UNKNOWN, with observed_at_unix_ms still 0).
  std::vector<std::string> touched;
  touched.reserve(results.size());
  for (const auto& probe : results) {
    const auto& name = probe.group_name();
    if (std::find(touched.begin(), touched.end(), name) == touched.end()) {
      touched.push_back(name);
    }
  }
  std::sort(touched.begin(), touched.end());

  std::vector<Event> events;
  for (const auto& name : touched) {
    auto groupIt = agent.groups.find(name);
    if (groupIt == agent.groups.end()) continue;
    auto& group = groupIt->second;

    const Health oldGroupHealth = group.health;
    const Health newGroupHealth = aggregateHealth(group);
    const bool recoverFromUnknown = group.recovered_from_unknown;
    group.health = newGroupHealth;
    group.updated_at_ms = now_ms;
    if (newGroupHealth != Health::unknown) {
      group.last_known_health = newGroupHealth;
      group.recovered_from_unknown = false;
    }

    const char* eventType = nullptr;
    if (oldGroupHealth == Health::up && newGroupHealth == Health::down) {
      eventType = "group.down";
    } else if (oldGroupHealth == Health::down && newGroupHealth == Health::up) {
      eventType = "group.recovered";
    } else if (oldGroupHealth == Health::unknown && newGroupHealth == Health::down) {
      eventType = "group.down";
    } else if (oldGroupHealth == Health::unknown && newGroupHealth == Health::up &&
               recoverFromUnknown) {
      eventType = "group.recovered";
    }
    if (eventType != nullptr) {
      events.push_back(makeGroupEvent(eventType, agent, group, healthName(oldGroupHealth),
                                      healthName(newGroupHealth), now_ms));
    }
  }
  return events;
}

void StateStore::rememberResultLocked(AgentRecord& agent, const std::string& result_id) {
  agent.result_id_order.push_back(result_id);
  agent.seen_result_ids.insert(result_id);
  while (agent.result_id_order.size() > result_dedup_capacity_) {
    const auto& oldest = agent.result_id_order.front();
    agent.seen_result_ids.erase(oldest);
    agent.result_id_order.pop_front();
  }
}

AgentStatus StateStore::copyAgentLocked(const AgentRecord& agent) const {
  AgentStatus copy;
  copy.agent_id = agent.agent_id;
  copy.session_id = agent.session_id;
  copy.online = agent.online;
  copy.revision = agent.revision;
  copy.has_snapshot = agent.has_snapshot;
  copy.connected_at_ms = agent.connected_at_ms;
  copy.last_seen_ms = agent.last_seen_ms;
  copy.disconnected_at_ms = agent.disconnected_at_ms;
  copy.groups.reserve(agent.groups.size());
  for (const auto& [group_name, group] : agent.groups) {
    (void)group_name;
    copy.groups.push_back(copyGroupLocked(agent, group));
  }
  return copy;
}

GroupStatus StateStore::copyGroupLocked(const AgentRecord& agent,
                                        const GroupRecord& group) const {
  GroupStatus copy;
  copy.agent_id = agent.agent_id;
  copy.name = group.definition.name();
  copy.health = group.health;
  copy.last_known_health = group.last_known_health;
  copy.revision = agent.revision;
  copy.updated_at_ms = group.updated_at_ms;
  copy.definition = group.definition;
  copy.targets.reserve(group.targets.size());
  for (const auto& [target_id, target] : group.targets) {
    (void)target_id;
    copy.targets.push_back(copyTargetLocked(agent, group, target));
  }
  return copy;
}

TargetStatus StateStore::copyTargetLocked(const AgentRecord& agent,
                                          const GroupRecord& group,
                                          const TargetRecord& target) const {
  TargetStatus copy;
  copy.agent_id = agent.agent_id;
  copy.group_name = group.definition.name();
  copy.target_id = target.definition.id();
  copy.health = target.health;
  copy.last_known_health = target.last_known_health;
  copy.group_revision = agent.revision;
  copy.observed_at_unix_ms = target.observed_at_unix_ms;
  copy.updated_at_ms = target.updated_at_ms;
  copy.duration_ms = target.duration_ms;
  copy.error = target.error;
  copy.consecutive_failures = target.consecutive_failures;
  copy.definition = target.definition;
  return copy;
}

}  // namespace liveness
