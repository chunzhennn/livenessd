#include <chrono>
#include <csignal>
#include <cstdint>
#include <iostream>
#include <thread>

#include "agent/agent_client.h"
#include "agent/scheduler.h"
#include "common/cli.h"
#include "common/config.h"
#include "common/logging.h"

namespace {
volatile std::sig_atomic_t stopping = 0;
volatile std::sig_atomic_t reloadRequested = 0;
void handleStop(int) { stopping = 1; }
void handleReload(int) { reloadRequested = 1; }

bool connectionSettingsEqual(const liveness::AgentConfig& left, const liveness::AgentConfig& right) {
  return left.agent_id == right.agent_id && left.server_address == right.server_address &&
         left.tls.ca_cert == right.tls.ca_cert && left.tls.certificate == right.tls.certificate &&
         left.tls.private_key == right.tls.private_key;
}
}

int main(int argc, char** argv) {
  try {
    const auto commandLine = liveness::parseCommandLine(argc, argv, "liveness-agent");
    if (commandLine.help) return 0;
    auto loaded = liveness::loadAgentConfig(commandLine.config_path);
    if (!loaded) {
      std::cerr << "liveness-agent: " << loaded.error().message << '\n';
      return 1;
    }
    auto config = std::move(*loaded);
    if (commandLine.check_config) {
      std::cout << "Configuration is valid\n";
      return 0;
    }

    liveness::agent::AgentClient client(config);
    liveness::Scheduler scheduler([&](std::vector<liveness::v1::ProbeResult> results) {
      client.publishResults(results);
    });
    scheduler.UpdateGroups(config.groups, 1);
    scheduler.Start();
    std::thread connection([&] { client.run(); });

    std::signal(SIGINT, handleStop);
    std::signal(SIGTERM, handleStop);
    std::signal(SIGHUP, handleReload);
    LIVENESS_INFO("liveness-agent started as ", config.agent_id);
    std::uint64_t revision = 1;
    while (stopping == 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      if (client.fatal()) {
        LIVENESS_ERROR("Stopping after non-retryable connection failure");
        stopping = 1;
        break;
      }
      if (reloadRequested != 0) {
        reloadRequested = 0;
        try {
          auto loadedUpdate = liveness::loadAgentConfig(commandLine.config_path);
          if (!loadedUpdate) throw std::runtime_error(loadedUpdate.error().message);
          auto updated = std::move(*loadedUpdate);
          if (!connectionSettingsEqual(config, updated)) {
            LIVENESS_ERROR("Ignoring reload: agent identity, server, and TLS changes require restart");
          } else {
            ++revision;
            scheduler.UpdateGroups(updated.groups, revision);
            client.updateGroups(updated.groups);
            config.groups = std::move(updated.groups);
            LIVENESS_INFO("Applied group configuration revision ", revision);
          }
        } catch (const std::exception& error) {
          LIVENESS_ERROR("Configuration reload rejected: ", error.what());
        }
      }
    }
    scheduler.Stop();
    client.stop();
    if (connection.joinable()) connection.join();
    LIVENESS_INFO("liveness-agent stopped");
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "liveness-agent: " << error.what() << '\n';
    return 1;
  }
}
