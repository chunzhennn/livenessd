#include "server/service.h"

#include <string>

#include <grpcpp/server_context.h>

#include "common/logging.h"
#include "common/model.h"
#include "common/validation.h"
#include "server/auth.h"

namespace liveness::server {
namespace {
constexpr std::uint32_t kProtocolVersion = 1;
}

AgentControlService::AgentControlService(const ServerConfig& config,
                                         StateStore& store,
                                         WebhookDispatcher& webhooks)
    : config_(config),
      allowed_agents_(config.allowed_agents.begin(), config.allowed_agents.end()),
      store_(store),
      webhooks_(webhooks) {}

void AgentControlService::beginShutdown() { shuttingDown_ = true; }

void AgentControlService::publishDisconnectEvents(const std::vector<Event>& events) {
  if (!shuttingDown_) webhooks_.publish(events);
}

grpc::Status AgentControlService::Connect(
    grpc::ServerContext* context,
    grpc::ServerReaderWriter<v1::ServerMessage, v1::ClientMessage>* stream) {
  v1::ClientMessage incoming;
  if (!stream->Read(&incoming) || !incoming.has_hello()) {
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "first message must be hello");
  }
  const auto& hello = incoming.hello();
  const std::string agentId = hello.agent_id();
  v1::ServerMessage response;
  if (hello.protocol_version() != kProtocolVersion || !validIdentifier(agentId)) {
    auto* ack = response.mutable_hello_ack();
    ack->set_accepted(false);
    ack->set_message("unsupported protocol version or invalid agent_id");
    stream->Write(response);
    return grpc::Status::OK;
  }
  if (auto authenticated = authenticateAgent(*context, agentId, allowed_agents_); !authenticated) {
    LIVENESS_WARN("Agent authentication rejected: ", agentId, ": ",
                  authErrorName(authenticated.error().code), ": ",
                  authenticated.error().detail);
    auto* ack = response.mutable_hello_ack();
    ack->set_accepted(false);
    ack->set_message("authentication failed");
    stream->Write(response);
    return grpc::Status::OK;
  }

  const auto sessionId = newUuid();
  auto registration = store_.RegisterAgent(agentId, sessionId);
  if (!registration.accepted) {
    auto* ack = response.mutable_hello_ack();
    ack->set_accepted(false);
    ack->set_message(registration.error);
    stream->Write(response);
    return grpc::Status::OK;
  }
  webhooks_.publish(registration.events);
  auto* helloAck = response.mutable_hello_ack();
  helloAck->set_accepted(true);
  helloAck->set_session_id(sessionId);
  helloAck->set_heartbeat_interval_ms(config_.heartbeat_interval_ms);
  if (!stream->Write(response)) {
    publishDisconnectEvents(store_.Disconnect(agentId, sessionId).events);
    return grpc::Status::OK;
  }
  LIVENESS_INFO("Agent connected: ", agentId, ", session ", sessionId);

  std::uint64_t lastSequence = 0;
  grpc::Status finalStatus = grpc::Status::OK;
  while (stream->Read(&incoming)) {
    if (incoming.has_hello()) {
      LIVENESS_WARN("Protocol violation from ", agentId, ": duplicate hello");
      finalStatus = grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "duplicate hello");
      break;
    } else if (incoming.has_heartbeat()) {
      auto touched = store_.Touch(agentId, sessionId);
      if (!touched.accepted) break;
      webhooks_.publish(touched.events);
    } else if (incoming.has_group_snapshot()) {
      const auto& snapshot = incoming.group_snapshot();
      auto applied = store_.ApplySnapshot(agentId, sessionId, snapshot);
      webhooks_.publish(applied.events);
      v1::ServerMessage ackMessage;
      auto* ack = ackMessage.mutable_group_snapshot_ack();
      ack->set_revision(snapshot.revision());
      ack->set_accepted(applied.accepted);
      if (!applied.accepted) ack->set_error(applied.error);
      for (const auto& groupAck : applied.group_acks) *ack->add_groups() = groupAck;
      if (!stream->Write(ackMessage)) break;
    } else if (incoming.has_result_batch()) {
      const auto& batch = incoming.result_batch();
      if (batch.sequence() <= lastSequence) {
        LIVENESS_WARN("Protocol violation from ", agentId, ": non-monotonic result sequence ",
                      batch.sequence(), " after ", lastSequence);
        v1::ServerMessage ackMessage;
        auto* ack = ackMessage.mutable_result_ack();
        ack->set_sequence(batch.sequence());
        ack->set_rejected(static_cast<std::uint32_t>(batch.results_size()));
        auto* item = ack->add_rejections();
        item->set_error("result batch sequence must be strictly increasing");
        stream->Write(ackMessage);
        continue;
      }
      lastSequence = batch.sequence();
      auto applied = store_.ApplyResults(agentId, batch);
      webhooks_.publish(applied.events);
      v1::ServerMessage ackMessage;
      auto* ack = ackMessage.mutable_result_ack();
      ack->set_sequence(batch.sequence());
      ack->set_accepted(static_cast<std::uint32_t>(applied.accepted));
      ack->set_rejected(static_cast<std::uint32_t>(applied.rejected));
      for (const auto& rejection : applied.rejections) {
        auto* item = ack->add_rejections();
        item->set_result_id(rejection.result_id);
        item->set_group_name(rejection.group_name);
        item->set_target_id(rejection.target_id);
        item->set_error(rejection.error);
      }
      if (!stream->Write(ackMessage)) break;
      if (applied.rejected > 0) {
        LIVENESS_DEBUG("Rejected ", applied.rejected, " results from ", agentId);
      }
    } else {
      LIVENESS_WARN("Protocol violation from ", agentId, ": message has no recognized payload");
      finalStatus = grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                                 "unrecognized client message");
      break;
    }
  }

  auto disconnected = store_.Disconnect(agentId, sessionId);
  publishDisconnectEvents(disconnected.events);
  LIVENESS_INFO("Agent disconnected: ", agentId, ", session ", sessionId);
  return finalStatus;
}

}  // namespace liveness::server
