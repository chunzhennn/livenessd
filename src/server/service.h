#pragma once

#include <atomic>
#include <string>
#include <unordered_set>

#include <grpcpp/support/status.h>

#include "common/config.h"
#include "liveness.grpc.pb.h"
#include "server/state_store.h"
#include "server/webhook.h"

namespace liveness::server {

class AgentControlService final : public v1::AgentControl::Service {
 public:
  AgentControlService(const ServerConfig& config, StateStore& store, WebhookDispatcher& webhooks);

  void beginShutdown();
  grpc::Status Connect(grpc::ServerContext* context,
                       grpc::ServerReaderWriter<v1::ServerMessage, v1::ClientMessage>* stream) override;

 private:
  void publishDisconnectEvents(const std::vector<Event>& events);

  ServerConfig config_;
  std::unordered_set<std::string> allowed_agents_;
  StateStore& store_;
  WebhookDispatcher& webhooks_;
  std::atomic<bool> shuttingDown_{false};
};

}  // namespace liveness::server
