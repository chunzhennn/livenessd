#include "common/model.h"
#include "common/validation.h"
#include "test_support.h"

namespace {

liveness::v1::Group group() {
  liveness::v1::Group value;
  value.set_name("web");
  value.set_interval_ms(1000);
  value.set_concurrency(2);
  value.set_timeout_ms(500);
  auto* target = value.add_targets();
  target->set_id("site");
  target->set_type(liveness::v1::HTTPS);
  target->set_url("https://example.com/health");
  target->set_timeout_ms(500);
  target->set_expected_status_min(200);
  target->set_expected_status_max(399);
  target->set_verify_tls(true);
  return value;
}

void eventJson() {
  liveness::Event event;
  event.id = "event-1";
  event.type = "target.down";
  event.agent_id = "agent-one";
  event.group_name = "web";
  event.target_id = "site";
  event.old_state = "UP";
  event.new_state = "DOWN";
  event.timestamp_ms = 123;
  event.group_revision = 7;
  event.error = "timeout";
  const auto json = event.toJson();
  CHECK_TRUE(json.find("\"type\":\"target.down\"") != std::string::npos);
  CHECK_TRUE(json.find("\"group_name\":\"web\"") != std::string::npos);
  CHECK_TRUE(json.find("\"error\":\"timeout\"") != std::string::npos);
  CHECK_EQ(event.entityKey(), "agent-one\nweb\nsite");
}

void serverEventJson() {
  liveness::Event event;
  event.id = "server-event-1";
  event.type = "server.started";
  event.old_state = "STARTING";
  event.new_state = "RUNNING";
  event.timestamp_ms = 456;
  const auto json = event.toJson();
  CHECK_TRUE(json.find("\"type\":\"server.started\"") != std::string::npos);
  CHECK_TRUE(json.find("\"old_state\":\"STARTING\"") != std::string::npos);
  CHECK_TRUE(json.find("\"new_state\":\"RUNNING\"") != std::string::npos);
  CHECK_TRUE(json.find("\"agent_id\"") == std::string::npos);
  CHECK_TRUE(json.find("\"group_name\"") == std::string::npos);
  CHECK_TRUE(json.find("\"target_id\"") == std::string::npos);
  CHECK_EQ(event.entityKey(), "server\nserver.started");
  event.type = "server.stopping";
  CHECK_EQ(event.entityKey(), "server\nserver.stopping");
}

void validation() {
  auto value = group();
  CHECK_TRUE(liveness::validateSnapshot({value}).empty());
  auto* duplicate = value.add_targets();
  duplicate->CopyFrom(value.targets(0));
  CHECK_TRUE(!liveness::validateSnapshot({value}).empty());
}

void uuidIsUnique() {
  CHECK_TRUE(liveness::newUuid() != liveness::newUuid());
}

}  // namespace

int main() {
  return test::run({
      {"event JSON", eventJson},
      {"server lifecycle event JSON", serverEventJson},
      {"group validation", validation},
      {"UUID uniqueness", uuidIsUnique},
  });
}
