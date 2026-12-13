#include <cstdint>
#include <string>
#include <vector>

#include "server/state_store.h"
#include "test_support.h"

namespace {

using liveness::Health;
using liveness::StateStore;
using liveness::v1::Group;
using liveness::v1::GroupSnapshot;
using liveness::v1::ProbeResult;
using liveness::v1::ResultBatch;
using liveness::v1::Target;

Target target(const std::string& id, const std::string& url = "https://example.com/health") {
  Target value;
  value.set_id(id);
  value.set_type(liveness::v1::HTTPS);
  value.set_url(url);
  value.set_timeout_ms(500);
  value.set_expected_status_min(200);
  value.set_expected_status_max(399);
  value.set_verify_tls(true);
  return value;
}

Group group(const std::string& name, const std::vector<Target>& targets) {
  Group value;
  value.set_name(name);
  value.set_interval_ms(1000);
  value.set_concurrency(2);
  value.set_timeout_ms(500);
  for (const auto& item : targets) *value.add_targets() = item;
  return value;
}

Group groupWithThreshold(const std::string& name, const std::vector<Target>& targets,
                         std::uint32_t failureThreshold) {
  Group value = group(name, targets);
  value.set_failure_threshold(failureThreshold);
  return value;
}

GroupSnapshot snapshot(std::uint64_t revision, const std::vector<Group>& groups) {
  GroupSnapshot value;
  value.set_revision(revision);
  for (const auto& item : groups) *value.add_groups() = item;
  return value;
}

ResultBatch resultBatch(const std::string& session,
                        const std::string& resultId,
                        const std::string& groupName,
                        std::uint64_t revision,
                        const std::string& targetId,
                        bool up) {
  ResultBatch batch;
  batch.set_session_id(session);
  batch.set_sequence(1);
  auto* result = batch.add_results();
  result->set_result_id(resultId);
  result->set_group_name(groupName);
  result->set_group_revision(revision);
  result->set_target_id(targetId);
  result->set_up(up);
  result->set_duration_ms(12.5);
  if (!up) result->set_error("probe failed");
  result->set_observed_at_unix_ms(900);
  return batch;
}

liveness::ResultsResult applyResult(StateStore& store,
                                    const std::string& session,
                                    const std::string& resultId,
                                    const std::string& groupName,
                                    std::uint64_t revision,
                                    const std::string& targetId,
                                    bool up,
                                    std::int64_t nowMs) {
  return store.ApplyResults(
      "agent", resultBatch(session, resultId, groupName, revision, targetId, up), nowMs);
}

// One round of probes: every target of the group reports in a single batch,
// exactly like Scheduler::runRound hands its results to the client.
liveness::ResultsResult applyRound(StateStore& store,
                                   const std::string& session,
                                   const std::string& groupName,
                                   std::uint64_t revision,
                                   const std::vector<std::pair<std::string, bool>>& outcomes,
                                   std::int64_t nowMs) {
  // result_id must be unique across the whole session, so successive rounds
  // cannot reuse the same ids.
  static std::uint64_t round = 0;
  const auto prefix = "round" + std::to_string(++round) + "-";
  ResultBatch batch;
  batch.set_session_id(session);
  batch.set_sequence(1);
  for (const auto& [targetId, up] : outcomes) {
    auto* result = batch.add_results();
    result->set_result_id(prefix + targetId);
    result->set_group_name(groupName);
    result->set_group_revision(revision);
    result->set_target_id(targetId);
    result->set_up(up);
    result->set_duration_ms(12.5);
    if (!up) result->set_error("probe failed");
    result->set_observed_at_unix_ms(900);
  }
  return store.ApplyResults("agent", batch, nowMs);
}

void firstRegistrationSnapshotAndInitialUpAreSilent() {
  StateStore store;
  const auto registration = store.RegisterAgent("agent", "session-1", 100);
  CHECK_TRUE(registration.accepted);
  CHECK_TRUE(registration.events.empty());

  const auto config = snapshot(1, {group("web", {target("one"), target("two")})});
  const auto applied = store.ApplySnapshot("agent", "session-1", config, 200);
  CHECK_TRUE(applied.accepted);
  CHECK_TRUE(applied.events.empty());
  CHECK_EQ(applied.group_acks.size(), 1U);
  CHECK_TRUE(applied.group_acks[0].accepted());

  const auto first = applyResult(store, "session-1", "result-1", "web", 1, "one", true, 300);
  CHECK_EQ(first.accepted, 1U);
  CHECK_TRUE(first.events.empty());
  CHECK_EQ(store.GetGroup("agent", "web")->health, Health::unknown);

  const auto second = applyResult(store, "session-1", "result-2", "web", 1, "two", true, 400);
  CHECK_EQ(second.accepted, 1U);
  CHECK_TRUE(second.events.empty());
  CHECK_EQ(store.GetGroup("agent", "web")->health, Health::up);
}

void upDownUpEmitsTargetAndGroupEvents() {
  StateStore store;
  CHECK_TRUE(store.RegisterAgent("agent", "session-1", 100).accepted);
  CHECK_TRUE(store.ApplySnapshot("agent", "session-1",
                                 snapshot(4, {group("web", {target("site")})}), 200)
                 .accepted);
  CHECK_TRUE(applyResult(store, "session-1", "up", "web", 4, "site", true, 300).events.empty());

  const auto down = applyResult(store, "session-1", "down", "web", 4, "site", false, 400);
  CHECK_EQ(down.accepted, 1U);
  CHECK_EQ(down.events.size(), 2U);
  CHECK_EQ(down.events[0].type, "target.down");
  CHECK_EQ(down.events[0].old_state, "UP");
  CHECK_EQ(down.events[0].new_state, "DOWN");
  CHECK_EQ(down.events[0].agent_id, "agent");
  CHECK_EQ(down.events[0].group_name.value(), "web");
  CHECK_EQ(down.events[0].target_id.value(), "site");
  CHECK_EQ(down.events[0].group_revision, 4U);
  CHECK_EQ(down.events[0].timestamp_ms, 400);
  CHECK_EQ(down.events[0].duration_ms.value(), 12.5);
  CHECK_EQ(down.events[0].error.value(), "probe failed");
  CHECK_EQ(down.events[1].type, "group.down");

  const auto recovered = applyResult(store, "session-1", "recovered", "web", 4, "site", true, 500);
  CHECK_EQ(recovered.accepted, 1U);
  CHECK_EQ(recovered.events.size(), 2U);
  CHECK_EQ(recovered.events[0].type, "target.recovered");
  CHECK_EQ(recovered.events[0].old_state, "DOWN");
  CHECK_EQ(recovered.events[0].new_state, "UP");
  CHECK_EQ(recovered.events[1].type, "group.recovered");
}

void sameRevisionSnapshotDoesNotResetState() {
  StateStore store;
  CHECK_TRUE(store.RegisterAgent("agent", "session-1", 100).accepted);
  const auto config = snapshot(7, {group("web", {target("site")})});
  CHECK_TRUE(store.ApplySnapshot("agent", "session-1", config, 200).accepted);
  CHECK_TRUE(applyResult(store, "session-1", "up", "web", 7, "site", true, 300).events.empty());

  const auto replay = store.ApplySnapshot("agent", "session-1", config, 400);
  CHECK_TRUE(replay.accepted);
  CHECK_TRUE(replay.events.empty());
  CHECK_EQ(store.GetTarget("agent", "web", "site")->health, Health::up);
  CHECK_EQ(store.GetGroup("agent", "web")->health, Health::up);
}

void staleSessionRevisionAndDuplicateResultsAreRejected() {
  StateStore store;
  CHECK_TRUE(store.RegisterAgent("agent", "session-2", 100).accepted);
  const auto config = snapshot(5, {group("web", {target("site")})});
  CHECK_TRUE(store.ApplySnapshot("agent", "session-2", config, 200).accepted);

  const auto oldSessionSnapshot = store.ApplySnapshot(
      "agent", "session-1", snapshot(6, {group("other", {target("site")})}), 300);
  CHECK_TRUE(!oldSessionSnapshot.accepted);
  CHECK_TRUE(!store.GetGroup("agent", "other").has_value());

  const auto oldSnapshot = store.ApplySnapshot(
      "agent", "session-2", snapshot(4, {group("replacement", {target("site")})}), 301);
  CHECK_TRUE(!oldSnapshot.accepted);
  CHECK_EQ(store.GetAgent("agent")->revision, 5U);

  const auto oldSession = applyResult(store, "session-1", "old-session", "web", 5, "site", true, 302);
  CHECK_EQ(oldSession.accepted, 0U);
  CHECK_EQ(oldSession.rejected, 1U);

  const auto oldRevision = applyResult(store, "session-2", "old-revision", "web", 4, "site", true, 303);
  CHECK_EQ(oldRevision.accepted, 0U);
  CHECK_EQ(oldRevision.rejected, 1U);
  CHECK_EQ(store.GetTarget("agent", "web", "site")->health, Health::unknown);

  CHECK_EQ(applyResult(store, "session-2", "duplicate", "web", 5, "site", true, 304).accepted, 1U);
  const auto duplicate = applyResult(store, "session-2", "duplicate", "web", 5, "site", false, 305);
  CHECK_EQ(duplicate.accepted, 0U);
  CHECK_EQ(duplicate.rejected, 1U);
  CHECK_EQ(duplicate.rejections[0].error, "duplicate result_id");
  CHECK_EQ(store.GetTarget("agent", "web", "site")->health, Health::up);
}

void timeoutDisconnectsOnceAndRetainsGroupsWithoutTargetUnknownEvents() {
  StateStore store;
  CHECK_TRUE(store.RegisterAgent("agent", "session-1", 1000).accepted);
  CHECK_TRUE(store.ApplySnapshot("agent", "session-1",
                                 snapshot(1, {group("web", {target("site")}),
                                              group("dns", {target("host")})}), 1100)
                 .accepted);
  CHECK_TRUE(applyResult(store, "session-1", "web-up", "web", 1, "site", true, 1200).events.empty());
  CHECK_TRUE(applyResult(store, "session-1", "dns-up", "dns", 1, "host", true, 1201).events.empty());

  // Snapshot/results refreshed last_seen at 1201; the agent is not yet idle.
  CHECK_TRUE(store.CheckTimeouts(5000, 6000).empty());
  const auto events = store.CheckTimeouts(5000, 6202);
  CHECK_EQ(events.size(), 3U);
  CHECK_EQ(events[0].type, "agent.down");
  CHECK_EQ(events[1].type, "group.unknown");
  CHECK_EQ(events[2].type, "group.unknown");
  for (const auto& event : events) CHECK_TRUE(event.type.find("target") == std::string::npos);

  const auto agent = store.GetAgent("agent");
  CHECK_TRUE(!agent->online);
  CHECK_EQ(agent->groups.size(), 2U);
  CHECK_EQ(store.GetGroup("agent", "web")->health, Health::unknown);
  CHECK_EQ(store.GetGroup("agent", "dns")->health, Health::unknown);
  CHECK_EQ(store.GetTarget("agent", "web", "site")->health, Health::unknown);
  CHECK_EQ(store.GetTarget("agent", "web", "site")->last_known_health.value(), Health::up);
  CHECK_TRUE(store.CheckTimeouts(5000, 12000).empty());
}

void reconnectRequiresNewSessionResultForRecovery() {
  StateStore store;
  CHECK_TRUE(store.RegisterAgent("agent", "session-1", 100).accepted);
  CHECK_TRUE(store.ApplySnapshot("agent", "session-1",
                                 snapshot(3, {group("web", {target("site")})}), 200)
                 .accepted);
  CHECK_TRUE(applyResult(store, "session-1", "initial-up", "web", 3, "site", true, 300).events.empty());
  CHECK_TRUE(store.CheckTimeouts(1000, 1100).empty());
  CHECK_EQ(store.CheckTimeouts(1000, 1301).size(), 2U);

  const auto reconnected = store.RegisterAgent("agent", "session-2", 1200);
  CHECK_TRUE(reconnected.accepted);
  CHECK_EQ(reconnected.events.size(), 1U);
  CHECK_EQ(reconnected.events[0].type, "agent.up");
  CHECK_EQ(store.GetTarget("agent", "web", "site")->health, Health::unknown);

  const auto stale = applyResult(store, "session-1", "stale-up", "web", 3, "site", true, 1300);
  CHECK_EQ(stale.accepted, 0U);
  CHECK_EQ(stale.rejected, 1U);
  CHECK_TRUE(stale.events.empty());
  CHECK_EQ(store.GetGroup("agent", "web")->health, Health::unknown);

  // Each new session starts a new revision namespace and must re-sync its
  // snapshot, even when the numeric revision repeats the previous session's.
  const auto resynced = store.ApplySnapshot(
      "agent", "session-2", snapshot(3, {group("web", {target("site")})}), 1350);
  CHECK_TRUE(resynced.accepted);
  const auto current = applyResult(store, "session-2", "current-up", "web", 3, "site", true, 1400);
  CHECK_EQ(current.accepted, 1U);
  CHECK_EQ(current.events.size(), 1U);
  CHECK_EQ(current.events[0].type, "group.recovered");
  CHECK_EQ(store.GetTarget("agent", "web", "site")->health, Health::up);
  CHECK_EQ(store.GetGroup("agent", "web")->health, Health::up);
}

void configurationUpdatePreservesOnlyUnchangedTargets() {
  StateStore store;
  CHECK_TRUE(store.RegisterAgent("agent", "session-1", 100).accepted);
  CHECK_TRUE(store.ApplySnapshot("agent", "session-1",
                                 snapshot(1, {group("web", {target("stable"), target("changing")})}), 200)
                 .accepted);
  CHECK_TRUE(applyResult(store, "session-1", "stable-up", "web", 1, "stable", true, 300).events.empty());
  CHECK_TRUE(applyResult(store, "session-1", "changing-up", "web", 1, "changing", true, 301).events.empty());

  const auto updated = store.ApplySnapshot(
      "agent", "session-1",
      snapshot(2, {group("web", {target("stable"),
                                 target("changing", "https://example.com/different")})}), 400);
  CHECK_TRUE(updated.accepted);
  CHECK_TRUE(updated.events.empty());
  CHECK_EQ(store.GetTarget("agent", "web", "stable")->health, Health::up);
  CHECK_EQ(store.GetTarget("agent", "web", "changing")->health, Health::unknown);
  CHECK_EQ(store.GetGroup("agent", "web")->health, Health::unknown);
}

void invalidSnapshotIsAtomic() {
  StateStore store;
  CHECK_TRUE(store.RegisterAgent("agent", "session-1", 100).accepted);
  CHECK_TRUE(store.ApplySnapshot("agent", "session-1",
                                 snapshot(1, {group("original", {target("site")})}), 200)
                 .accepted);
  CHECK_TRUE(applyResult(store, "session-1", "up", "original", 1, "site", true, 300).events.empty());

  const auto invalid = snapshot(2, {group("new-valid", {target("site")}), group("broken", {})});
  const auto rejected = store.ApplySnapshot("agent", "session-1", invalid, 400);
  CHECK_TRUE(!rejected.accepted);
  CHECK_EQ(rejected.group_acks.size(), 2U);
  CHECK_TRUE(!rejected.group_acks[0].accepted());
  CHECK_TRUE(!rejected.group_acks[1].accepted());
  CHECK_EQ(store.GetAgent("agent")->revision, 1U);
  CHECK_TRUE(!store.GetGroup("agent", "new-valid").has_value());
  CHECK_EQ(store.GetGroup("agent", "original")->health, Health::up);
  CHECK_EQ(store.GetTarget("agent", "original", "site")->health, Health::up);
}


void snapshotAndResultsRefreshHeartbeat() {
  StateStore store;
  CHECK_TRUE(store.RegisterAgent("agent", "session-1", 100).accepted);
  CHECK_TRUE(store.ApplySnapshot("agent", "session-1",
                                 snapshot(1, {group("web", {target("site")})}), 400)
                 .accepted);
  CHECK_EQ(store.GetAgent("agent")->last_seen_ms, 400);
  CHECK_EQ(applyResult(store, "session-1", "result-1", "web", 1, "site", true, 900).accepted, 1U);
  CHECK_EQ(store.GetAgent("agent")->last_seen_ms, 900);
  CHECK_TRUE(store.CheckTimeouts(1000, 1500).empty());

  const auto events = store.CheckTimeouts(1000, 1901);
  CHECK_EQ(events.size(), 2U);
  CHECK_EQ(events[0].type, "agent.down");
  CHECK_EQ(events[1].type, "group.unknown");
}

void serverLimitsRejectSnapshotAtomically() {
  liveness::ServerLimits limits;
  limits.max_groups_per_agent = 1;
  limits.max_targets_per_group = 1;
  limits.max_group_concurrency = 1;
  StateStore store(limits);
  CHECK_TRUE(store.RegisterAgent("agent", "session-1", 100).accepted);

  const auto limitedGroup = [](const std::string& name, const std::vector<Target>& targets) {
    auto value = group(name, targets);
    value.set_concurrency(1);
    return value;
  };
  const auto tooManyTargets = store.ApplySnapshot(
      "agent", "session-1",
      snapshot(1, {limitedGroup("web", {target("one"), target("two")})}), 200);
  CHECK_TRUE(!tooManyTargets.accepted);
  CHECK_TRUE(!store.GetGroup("agent", "web").has_value());

  const auto tooManyGroups = store.ApplySnapshot(
      "agent", "session-1",
      snapshot(2, {limitedGroup("one", {target("site")}),
                   limitedGroup("two", {target("site")})}), 300);
  CHECK_TRUE(!tooManyGroups.accepted);

  auto concurrent = limitedGroup("web", {target("site")});
  concurrent.set_concurrency(2);
  const auto tooConcurrent = store.ApplySnapshot(
      "agent", "session-1", snapshot(3, {concurrent}), 400);
  CHECK_TRUE(!tooConcurrent.accepted);
}


void reconnectWithSameRevisionStillAppliesNewSnapshot() {
  StateStore store;
  CHECK_TRUE(store.RegisterAgent("agent", "session-1", 100).accepted);
  CHECK_TRUE(store.ApplySnapshot("agent", "session-1",
                                 snapshot(1, {group("old", {target("site")})}), 200)
                 .accepted);
  CHECK_EQ(store.CheckTimeouts(1000, 1301).size(), 2U);

  CHECK_TRUE(store.RegisterAgent("agent", "session-2", 1400).accepted);
  const auto resynced = store.ApplySnapshot(
      "agent", "session-2", snapshot(1, {group("new", {target("site")})}), 1500);
  CHECK_TRUE(resynced.accepted);
  CHECK_TRUE(store.GetGroup("agent", "new").has_value());
  CHECK_TRUE(!store.GetGroup("agent", "old").has_value());
  CHECK_EQ(store.GetAgent("agent")->revision, 1U);
}

void groupEventsCarryPerTargetState() {
  StateStore store;
  CHECK_TRUE(store.RegisterAgent("agent", "session-1", 100).accepted);
  CHECK_TRUE(store.ApplySnapshot("agent", "session-1",
                                 snapshot(4, {group("web", {target("site"), target("api")})}), 200)
                 .accepted);
  CHECK_TRUE(applyResult(store, "session-1", "site-up", "web", 4, "site", true, 300).events.empty());
  CHECK_TRUE(applyResult(store, "session-1", "api-up", "web", 4, "api", true, 310).events.empty());

  const auto down = applyResult(store, "session-1", "api-down", "web", 4, "api", false, 400);
  CHECK_EQ(down.events.size(), 2U);
  // The target event stays a single-entity event without an embedded snapshot.
  CHECK_EQ(down.events[0].type, "target.down");
  CHECK_TRUE(down.events[0].targets.empty());

  const auto& groupEvent = down.events[1];
  CHECK_EQ(groupEvent.type, "group.down");
  CHECK_EQ(groupEvent.targets.size(), 2U);

  const auto find = [&](const std::string& id) -> const liveness::TargetState& {
    for (const auto& item : groupEvent.targets) {
      if (item.target_id == id) return item;
    }
    throw std::runtime_error("target missing from group event: " + id);
  };
  const auto& api = find("api");
  CHECK_EQ(api.health, "DOWN");
  CHECK_EQ(api.last_known.value(), "DOWN");
  CHECK_EQ(api.observed_at_unix_ms, 900);
  CHECK_EQ(api.updated_at_ms, 400);
  CHECK_EQ(api.duration_ms.value(), 12.5);
  CHECK_EQ(api.error.value(), "probe failed");
  CHECK_EQ(api.url.value(), "https://example.com/health");
  CHECK_TRUE(!api.host.has_value());

  const auto& site = find("site");
  CHECK_EQ(site.health, "UP");
  CHECK_EQ(site.last_known.value(), "UP");
  CHECK_EQ(site.observed_at_unix_ms, 900);
  CHECK_EQ(site.updated_at_ms, 300);
  CHECK_TRUE(!site.reset_by_configuration);

  // The JSON payload is what receivers actually see.
  const auto json = groupEvent.toJson();
  CHECK_TRUE(json.find("\"targets\"") != std::string::npos);
  CHECK_TRUE(json.find("\"target_id\":\"api\"") != std::string::npos);
  CHECK_TRUE(json.find("\"targets_down\":1") != std::string::npos);
  CHECK_TRUE(json.find("\"targets_up\":1") != std::string::npos);
  CHECK_TRUE(json.find("\"observed_at_unix_ms\":900") != std::string::npos);
}

void groupUnknownCarriesLastKnownPerTargetState() {
  StateStore store;
  CHECK_TRUE(store.RegisterAgent("agent", "session-1", 1000).accepted);
  CHECK_TRUE(store.ApplySnapshot("agent", "session-1",
                                 snapshot(1, {group("web", {target("site")})}), 1100)
                 .accepted);
  CHECK_TRUE(applyResult(store, "session-1", "site-up", "web", 1, "site", true, 1200).events.empty());
  CHECK_TRUE(store.CheckTimeouts(5000, 6000).empty());
  const auto events = store.CheckTimeouts(5000, 6201);
  CHECK_EQ(events.size(), 2U);
  CHECK_EQ(events[1].type, "group.unknown");
  CHECK_EQ(events[1].targets.size(), 1U);
  const auto& site = events[1].targets[0];
  CHECK_EQ(site.target_id, "site");
  CHECK_EQ(site.health, "UNKNOWN");
  // Losing the agent must not erase evidence of the last real probe.
  CHECK_EQ(site.last_known.value(), "UP");
  CHECK_EQ(site.observed_at_unix_ms, 900);
}

void configurationResetIsMarkedInGroupEvents() {
  StateStore store;
  CHECK_TRUE(store.RegisterAgent("agent", "session-1", 100).accepted);
  CHECK_TRUE(store.ApplySnapshot("agent", "session-1",
                                 snapshot(1, {group("web", {target("stable"), target("changing")})}), 200)
                 .accepted);
  CHECK_TRUE(applyResult(store, "session-1", "stable-up", "web", 1, "stable", true, 300).events.empty());
  CHECK_TRUE(applyResult(store, "session-1", "changing-up", "web", 1, "changing", true, 301).events.empty());
  CHECK_TRUE(store.ApplySnapshot(
                 "agent", "session-1",
                 snapshot(2, {group("web", {target("stable"),
                                            target("changing", "https://example.com/different")})}), 400)
                 .accepted);

  // A redefined target reads UNKNOWN again; drive the group DOWN so a group
  // event is emitted and its embedded snapshot can be inspected.
  const auto down = applyResult(store, "session-1", "stable-down", "web", 2, "stable", false, 500);
  CHECK_EQ(down.events.size(), 2U);
  CHECK_EQ(down.events[0].type, "target.down");
  const auto& groupEvent = down.events[1];
  CHECK_EQ(groupEvent.type, "group.down");
  CHECK_EQ(groupEvent.targets.size(), 2U);
  for (const auto& item : groupEvent.targets) {
    if (item.target_id == "changing") {
      CHECK_EQ(item.health, "UNKNOWN");
      CHECK_TRUE(item.reset_by_configuration);
      CHECK_EQ(item.url.value(), "https://example.com/different");
    } else {
      CHECK_EQ(item.health, "DOWN");
      CHECK_TRUE(!item.reset_by_configuration);
    }
  }
}

// A round that fails on its FIRST target used to emit group.down while the
// rest of the batch had not been applied yet, so every other target still read
// UNKNOWN with observed_at_unix_ms == 0. The group event must describe the
// round's complete outcome instead.
void groupEventDescribesWholeBatchNotFirstFailure() {
  StateStore store;
  CHECK_TRUE(store.RegisterAgent("agent", "session-1", 100).accepted);
  CHECK_TRUE(store.ApplySnapshot(
                 "agent", "session-1",
                 snapshot(1, {group("batch", {target("alpha"), target("bravo"),
                                               target("charlie"), target("delta")})}),
                 200)
                 .accepted);

  // alpha fails first in the batch; the remaining targets succeed.
  const auto round1 = applyRound(store, "session-1", "batch", 1,
                                 {{"alpha", false}, {"bravo", true}, {"charlie", true},
                                  {"delta", true}},
                                 300);
  CHECK_EQ(round1.accepted, 4U);
  CHECK_EQ(round1.events.size(), 1U);
  CHECK_EQ(round1.events[0].type, "group.down");

  const auto& groupEvent = round1.events[0];
  CHECK_EQ(groupEvent.targets.size(), 4U);
  for (const auto& item : groupEvent.targets) {
    // Every target carries the round's real observation, not a mid-batch zero.
    CHECK_EQ(item.observed_at_unix_ms, 900);
    CHECK_TRUE(!item.reset_by_configuration);
    if (item.target_id == "alpha") {
      CHECK_EQ(item.health, "DOWN");
      CHECK_EQ(item.error.value(), "probe failed");
    } else {
      CHECK_EQ(item.health, "UP");
      CHECK_EQ(item.last_known.value(), "UP");
    }
  }
  const auto json = groupEvent.toJson();
  CHECK_TRUE(json.find("\"targets_down\":1") != std::string::npos);
  CHECK_TRUE(json.find("\"targets_up\":3") != std::string::npos);
  CHECK_TRUE(json.find("\"targets_unknown\":0") != std::string::npos);

  // Recovery in one round emits a single group.recovered with every target UP.
  const auto round2 = applyRound(store, "session-1", "batch", 1,
                                 {{"alpha", true}, {"bravo", true}, {"charlie", true},
                                  {"delta", true}},
                                 400);
  CHECK_EQ(round2.events.size(), 2U);
  CHECK_EQ(round2.events[0].type, "target.recovered");
  CHECK_EQ(round2.events[1].type, "group.recovered");
  CHECK_EQ(round2.events[1].targets.size(), 4U);
  for (const auto& item : round2.events[1].targets) CHECK_EQ(item.health, "UP");
}

// Two groups failing in the same batch each get exactly one group event.
void oneGroupEventPerGroupPerBatch() {
  StateStore store;
  CHECK_TRUE(store.RegisterAgent("agent", "session-1", 100).accepted);
  CHECK_TRUE(store.ApplySnapshot("agent", "session-1",
                                 snapshot(1, {group("web", {target("a"), target("b")}),
                                              group("dns", {target("c")})}), 200)
                 .accepted);
  CHECK_TRUE(applyRound(store, "session-1", "web", 1, {{"a", true}, {"b", true}}, 250).events.empty());
  CHECK_TRUE(applyRound(store, "session-1", "dns", 1, {{"c", true}}, 260).events.empty());

  ResultBatch batch;
  batch.set_session_id("session-1");
  batch.set_sequence(1);
  const auto add = [&](const std::string& id, const std::string& grp, const std::string& targetId,
                       bool up) {
    auto* result = batch.add_results();
    result->set_result_id(id);
    result->set_group_name(grp);
    result->set_group_revision(1);
    result->set_target_id(targetId);
    result->set_up(up);
    result->set_observed_at_unix_ms(900);
  };
  add("w-a", "web", "a", false);
  add("w-b", "web", "b", false);
  add("d-c", "dns", "c", false);
  const auto applied = store.ApplyResults("agent", batch, 300);
  CHECK_EQ(applied.accepted, 3U);

  std::size_t groupDown = 0;
  for (const auto& event : applied.events) {
    if (event.type == "group.down") ++groupDown;
  }
  CHECK_EQ(groupDown, 2U);
}


// A group's failure_threshold debounces a flapping target: the target, and with
// it the group, only reads DOWN after that many consecutive failures.
void failureThresholdDebouncesTargetDown() {
  StateStore store;
  CHECK_TRUE(store.RegisterAgent("agent", "session-1", 100).accepted);
  CHECK_TRUE(store.ApplySnapshot("agent", "session-1",
                                 snapshot(1, {groupWithThreshold("web", {target("site")}, 3)}), 200)
                 .accepted);

  // Establish UP first so the threshold is measured against a known baseline.
  CHECK_TRUE(applyResult(store, "session-1", "up-1", "web", 1, "site", true, 300).events.empty());
  CHECK_EQ(store.GetTarget("agent", "web", "site")->health, Health::up);

  // First failure: still UP, no event, and the run is recorded.
  const auto first = applyResult(store, "session-1", "fail-1", "web", 1, "site", false, 400);
  CHECK_TRUE(first.events.empty());
  CHECK_EQ(store.GetTarget("agent", "web", "site")->health, Health::up);
  CHECK_EQ(store.GetGroup("agent", "web")->health, Health::up);
  CHECK_EQ(store.GetTarget("agent", "web", "site")->consecutive_failures, 1U);

  // Second failure: still UP.
  const auto second = applyResult(store, "session-1", "fail-2", "web", 1, "site", false, 500);
  CHECK_TRUE(second.events.empty());
  CHECK_EQ(store.GetTarget("agent", "web", "site")->health, Health::up);

  // Third failure reaches the threshold: target.down then group.down.
  const auto third = applyResult(store, "session-1", "fail-3", "web", 1, "site", false, 600);
  CHECK_EQ(third.events.size(), 2U);
  CHECK_EQ(third.events[0].type, "target.down");
  CHECK_EQ(third.events[0].old_state, "UP");
  CHECK_EQ(third.events[0].new_state, "DOWN");
  CHECK_EQ(third.events[1].type, "group.down");
  CHECK_EQ(store.GetTarget("agent", "web", "site")->health, Health::down);
  CHECK_EQ(store.GetTarget("agent", "web", "site")->consecutive_failures, 3U);

  // The embedded snapshot reports how deep the failure run is.
  const auto& groupEvent = third.events[1];
  CHECK_EQ(groupEvent.targets.size(), 1U);
  CHECK_EQ(groupEvent.targets[0].consecutive_failures, 3U);
  CHECK_TRUE(groupEvent.toJson().find("\"consecutive_failures\":3") != std::string::npos);

  // A single success clears the run and recovers immediately.
  const auto recovered = applyResult(store, "session-1", "up-2", "web", 1, "site", true, 700);
  CHECK_EQ(recovered.events.size(), 2U);
  CHECK_EQ(recovered.events[0].type, "target.recovered");
  CHECK_EQ(recovered.events[1].type, "group.recovered");
  CHECK_EQ(store.GetTarget("agent", "web", "site")->consecutive_failures, 0U);
  CHECK_EQ(store.GetTarget("agent", "web", "site")->health, Health::up);
}

// One success in the middle of a failing run must reset the count, otherwise
// an occasionally-reachable target would accumulate its way to DOWN.
void successResetsFailureRun() {
  StateStore store;
  CHECK_TRUE(store.RegisterAgent("agent", "session-1", 100).accepted);
  CHECK_TRUE(store.ApplySnapshot("agent", "session-1",
                                 snapshot(1, {groupWithThreshold("web", {target("site")}, 3)}), 200)
                 .accepted);

  CHECK_TRUE(applyResult(store, "session-1", "r1", "web", 1, "site", true, 300).events.empty());
  CHECK_TRUE(applyResult(store, "session-1", "r2", "web", 1, "site", false, 400).events.empty());
  CHECK_TRUE(applyResult(store, "session-1", "r3", "web", 1, "site", false, 500).events.empty());
  CHECK_EQ(store.GetTarget("agent", "web", "site")->consecutive_failures, 2U);

  // Success resets the run before the threshold is reached: never goes DOWN.
  CHECK_TRUE(applyResult(store, "session-1", "r4", "web", 1, "site", true, 600).events.empty());
  CHECK_EQ(store.GetTarget("agent", "web", "site")->consecutive_failures, 0U);
  CHECK_EQ(store.GetTarget("agent", "web", "site")->health, Health::up);

  // Two more failures are still not enough after the reset.
  CHECK_TRUE(applyResult(store, "session-1", "r5", "web", 1, "site", false, 700).events.empty());
  CHECK_TRUE(applyResult(store, "session-1", "r6", "web", 1, "site", false, 800).events.empty());
  CHECK_EQ(store.GetTarget("agent", "web", "site")->health, Health::up);
}

// A target that has never succeeded stays UNKNOWN until the run is long enough,
// so a genuinely dead target is still reported promptly once it is confirmed.
void neverHealthyTargetWaitsForThreshold() {
  StateStore store;
  CHECK_TRUE(store.RegisterAgent("agent", "session-1", 100).accepted);
  CHECK_TRUE(store.ApplySnapshot("agent", "session-1",
                                 snapshot(1, {groupWithThreshold("web", {target("site")}, 2)}), 200)
                 .accepted);

  const auto first = applyResult(store, "session-1", "f1", "web", 1, "site", false, 300);
  CHECK_TRUE(first.events.empty());
  CHECK_EQ(store.GetTarget("agent", "web", "site")->health, Health::unknown);
  CHECK_EQ(store.GetGroup("agent", "web")->health, Health::unknown);

  const auto second = applyResult(store, "session-1", "f2", "web", 1, "site", false, 400);
  CHECK_EQ(second.events.size(), 1U);
  CHECK_EQ(second.events[0].type, "group.down");
  CHECK_EQ(second.events[0].old_state, "UNKNOWN");
  CHECK_EQ(store.GetTarget("agent", "web", "site")->health, Health::down);
}

// An unset threshold keeps the historical behaviour: one failure is enough.
void defaultThresholdFailsImmediately() {
  StateStore store;
  CHECK_TRUE(store.RegisterAgent("agent", "session-1", 100).accepted);
  CHECK_TRUE(store.ApplySnapshot("agent", "session-1",
                                 snapshot(1, {group("web", {target("site")})}), 200)
                 .accepted);
  CHECK_TRUE(applyResult(store, "session-1", "up", "web", 1, "site", true, 300).events.empty());
  const auto down = applyResult(store, "session-1", "f1", "web", 1, "site", false, 400);
  CHECK_EQ(down.events.size(), 2U);
  CHECK_EQ(down.events[0].type, "target.down");
  CHECK_EQ(store.GetTarget("agent", "web", "site")->consecutive_failures, 1U);

  // Threshold 1 and threshold 0 are equivalent.
  StateStore explicitOne;
  CHECK_TRUE(explicitOne.RegisterAgent("agent", "session-1", 100).accepted);
  CHECK_TRUE(explicitOne.ApplySnapshot("agent", "session-1",
                                       snapshot(1, {groupWithThreshold("web", {target("site")}, 1)}), 200)
                 .accepted);
  CHECK_TRUE(applyResult(explicitOne, "session-1", "up", "web", 1, "site", true, 300).events.empty());
  CHECK_EQ(applyResult(explicitOne, "session-1", "f1", "web", 1, "site", false, 400).events.size(), 2U);
}

// Only the target that actually reached its threshold flips; a healthy sibling
// keeps the group UP, which is what makes the debounce useful.
void thresholdIsPerTargetAndGroupFollows() {
  StateStore store;
  CHECK_TRUE(store.RegisterAgent("agent", "session-1", 100).accepted);
  CHECK_TRUE(store.ApplySnapshot(
                 "agent", "session-1",
                 snapshot(1, {groupWithThreshold("web", {target("a"), target("b")}, 2)}), 200)
                 .accepted);
  CHECK_TRUE(applyResult(store, "session-1", "a-up", "web", 1, "a", true, 300).events.empty());
  CHECK_TRUE(applyResult(store, "session-1", "b-up", "web", 1, "b", true, 301).events.empty());

  CHECK_TRUE(applyResult(store, "session-1", "a-f1", "web", 1, "a", false, 400).events.empty());
  CHECK_EQ(store.GetGroup("agent", "web")->health, Health::up);

  const auto flipped = applyResult(store, "session-1", "a-f2", "web", 1, "a", false, 401);
  CHECK_EQ(flipped.events.size(), 2U);
  CHECK_EQ(flipped.events[0].type, "target.down");
  CHECK_EQ(flipped.events[1].type, "group.down");
  CHECK_EQ(store.GetTarget("agent", "web", "a")->health, Health::down);
  CHECK_EQ(store.GetTarget("agent", "web", "b")->health, Health::up);
  CHECK_EQ(store.GetTarget("agent", "web", "b")->consecutive_failures, 0U);
}

}  // namespace

int main() {
  return test::run({
      {"first registration snapshot and initial UP are silent", firstRegistrationSnapshotAndInitialUpAreSilent},
      {"UP DOWN UP emits target and group events", upDownUpEmitsTargetAndGroupEvents},
      {"same revision snapshot does not reset state", sameRevisionSnapshotDoesNotResetState},
      {"stale session revision and duplicate results are rejected", staleSessionRevisionAndDuplicateResultsAreRejected},
      {"timeout disconnects once and retains groups", timeoutDisconnectsOnceAndRetainsGroupsWithoutTargetUnknownEvents},
      {"reconnect requires new session result for recovery", reconnectRequiresNewSessionResultForRecovery},
      {"reconnect with same revision applies new snapshot", reconnectWithSameRevisionStillAppliesNewSnapshot},
      {"configuration update preserves only unchanged targets", configurationUpdatePreservesOnlyUnchangedTargets},
      {"invalid snapshot is atomic", invalidSnapshotIsAtomic},
      {"snapshot and results refresh heartbeat", snapshotAndResultsRefreshHeartbeat},
      {"server limits reject snapshot atomically", serverLimitsRejectSnapshotAtomically},
      {"group events carry per-target state", groupEventsCarryPerTargetState},
      {"group UNKNOWN carries last-known per-target state", groupUnknownCarriesLastKnownPerTargetState},
      {"configuration reset is marked in group events", configurationResetIsMarkedInGroupEvents},
      {"group event describes whole batch not first failure", groupEventDescribesWholeBatchNotFirstFailure},
      {"one group event per group per batch", oneGroupEventPerGroupPerBatch},
      {"failure threshold debounces target down", failureThresholdDebouncesTargetDown},
      {"success resets the failure run", successResetsFailureRun},
      {"never-healthy target waits for threshold", neverHealthyTargetWaitsForThreshold},
      {"default threshold fails immediately", defaultThresholdFailsImmediately},
      {"threshold is per target and group follows", thresholdIsPerTargetAndGroupFollows},
  });
}
