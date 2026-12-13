#include "common/model.h"

#include <array>
#include <chrono>
#include <iomanip>
#include <sstream>
#include <stdexcept>

#include <nlohmann/json.hpp>
#include <openssl/rand.h>

namespace liveness {

const char* healthName(Health health) {
  switch (health) {
    case Health::unknown: return "UNKNOWN";
    case Health::up: return "UP";
    case Health::down: return "DOWN";
  }
  throw std::invalid_argument("invalid health value");
}

std::int64_t unixTimeMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

std::string newUuid() {
  std::array<unsigned char, 16> bytes{};
  if (RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) != 1) {
    throw std::runtime_error("cannot obtain cryptographically secure random bytes");
  }
  bytes[6] = static_cast<unsigned char>((bytes[6] & 0x0fU) | 0x40U);
  bytes[8] = static_cast<unsigned char>((bytes[8] & 0x3fU) | 0x80U);
  std::ostringstream out;
  out << std::hex << std::setfill('0');
  for (std::size_t i = 0; i < bytes.size(); ++i) {
    if (i == 4 || i == 6 || i == 8 || i == 10) out << '-';
    out << std::setw(2) << static_cast<unsigned>(bytes[i]);
  }
  return out.str();
}

std::string Event::entityKey() const {
  if (!agent_id) return "server\n" + type;
  return *agent_id + "\n" + group_name.value_or("") + "\n" + target_id.value_or("");
}

std::string Event::toJson() const {
  nlohmann::json json{
      {"id", id},
      {"type", type},
      {"old_state", old_state},
      {"new_state", new_state},
      {"timestamp_ms", timestamp_ms},
      {"group_revision", group_revision},
  };
  if (agent_id) json["agent_id"] = *agent_id;
  if (group_name) json["group_name"] = *group_name;
  if (target_id) json["target_id"] = *target_id;
  if (duration_ms) json["duration_ms"] = *duration_ms;
  if (error && !error->empty()) json["error"] = *error;
  if (!targets.empty()) {
    std::size_t downCount = 0;
    std::size_t upCount = 0;
    std::size_t unknownCount = 0;
    auto& array = json["targets"] = nlohmann::json::array();
    for (const auto& target : targets) {
      if (target.health == "DOWN") {
        ++downCount;
      } else if (target.health == "UP") {
        ++upCount;
      } else {
        ++unknownCount;
      }
      nlohmann::json entry{
          {"target_id", target.target_id},
          {"health", target.health},
          {"observed_at_unix_ms", target.observed_at_unix_ms},
          {"updated_at_ms", target.updated_at_ms},
      };
      if (target.last_known) entry["last_known_health"] = *target.last_known;
      if (target.duration_ms) entry["duration_ms"] = *target.duration_ms;
      if (target.error && !target.error->empty()) entry["error"] = *target.error;
      if (target.url) entry["url"] = *target.url;
      if (target.host) entry["host"] = *target.host;
      if (target.consecutive_failures > 0) {
        entry["consecutive_failures"] = target.consecutive_failures;
      }
      if (target.reset_by_configuration) entry["reset_by_configuration"] = true;
      array.push_back(std::move(entry));
    }
    json["targets_down"] = downCount;
    json["targets_up"] = upCount;
    json["targets_unknown"] = unknownCount;
  }
  return json.dump();
}

}  // namespace liveness
