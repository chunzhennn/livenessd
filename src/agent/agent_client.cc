#include "agent/agent_client.h"

#include <algorithm>
#include <chrono>
#include <random>
#include <stdexcept>
#include <thread>
#include <utility>

#include <grpcpp/create_channel.h>
#include <grpcpp/security/credentials.h>

#include "common/logging.h"
#include "common/model.h"
#include "common/scope_exit.h"

namespace liveness::agent {
namespace {
using Clock = std::chrono::steady_clock;
constexpr std::uint32_t kProtocolVersion = 1;
}

AgentClient::AgentClient(AgentConfig config)
    : config_(std::move(config)), groups_(config_.groups) {}

AgentClient::~AgentClient() { stop(); }

std::shared_ptr<grpc::Channel> AgentClient::createChannel() const {
  const auto ca = readTextFile(config_.tls.ca_cert);
  const auto certificate = readTextFile(config_.tls.certificate);
  const auto privateKey = readTextFile(config_.tls.private_key);
  if (!ca) throw std::runtime_error(ca.error().message);
  if (!certificate) throw std::runtime_error(certificate.error().message);
  if (!privateKey) throw std::runtime_error(privateKey.error().message);
  grpc::SslCredentialsOptions tls;
  tls.pem_root_certs = *ca;
  tls.pem_cert_chain = *certificate;
  tls.pem_private_key = *privateKey;
  grpc::ChannelArguments arguments;
  // Deliberately no HTTP/2 keepalive (GRPC_ARG_KEEPALIVE_TIME_MS). The protocol
  // already sends an application-level Heartbeat every heartbeat_interval_ms
  // over the open stream, and the server reclaims stale sessions with
  // heartbeat_timeout_ms, so transport pings add nothing but trouble: gRPC
  // servers drop clients that ping faster than their minimum receive-ping
  // interval (300s by default) with GOAWAY/ENHANCE_YOUR_CALM "too_many_pings",
  // which here produced a reconnect loop and a fresh UNKNOWN baseline every
  // few minutes. A single long-lived stream also detects a dead peer through
  // TCP once the stream is written to, which the heartbeat already guarantees.
  arguments.SetMaxSendMessageSize(16 * 1024 * 1024);
  arguments.SetMaxReceiveMessageSize(16 * 1024 * 1024);
  return grpc::CreateCustomChannel(config_.server_address, grpc::SslCredentials(tls), arguments);
}

void AgentClient::run() {
  auto backoff = std::chrono::milliseconds(config_.reconnect_initial_ms);
  const auto maximum = std::chrono::milliseconds(config_.reconnect_max_ms);
  while (!stopping_.load() && !fatal_.load()) {
    try {
      const auto channel = createChannel();
      runConnection(channel);
    } catch (const std::exception& error) {
      if (!stopping_.load()) LIVENESS_ERROR("Agent connection error: ", error.what());
    }
    if (fatal_.load()) break;
    reporting_.store(false);
    {
      std::lock_guard lock(mutex_);
      session_id_.clear();
      clearPendingResultsLocked();
      // A reconnect always starts a new session. Rebuild the snapshot even if
      // no configuration changed, while preserving the monotonic revision.
      pending_snapshot_ = snapshotLocked();
      active_context_ = nullptr;
    }
    if (stopping_.load()) break;
    static thread_local std::mt19937 generator{std::random_device{}()};
    std::uniform_int_distribution<std::int64_t> jitter(0, backoff.count() / 2);
    const auto delay = backoff + std::chrono::milliseconds(jitter(generator));
    LIVENESS_INFO("Reconnecting in ", delay.count(), " ms");
    std::unique_lock lock(mutex_);
    wakeup_.wait_for(lock, delay, [&] { return stopping_.load(); });
    lock.unlock();
    backoff = std::min(backoff * 2, maximum);
  }
}

void AgentClient::runConnection(const std::shared_ptr<grpc::Channel>& channel) {
  grpc::ClientContext context;
  context.set_wait_for_ready(false);
  {
    std::lock_guard lock(mutex_);
    active_context_ = &context;
  }
  auto clearContext = onScopeExit([&] {
    std::lock_guard lock(mutex_);
    if (active_context_ == &context) active_context_ = nullptr;
  });
  (void)clearContext;
  broken_.store(false);
  reporting_.store(false);
  auto stub = v1::AgentControl::NewStub(channel);
  auto stream = stub->Connect(&context);
  if (!stream) throw std::runtime_error("cannot create gRPC stream");

  v1::ClientMessage helloMessage;
  auto* hello = helloMessage.mutable_hello();
  hello->set_agent_id(config_.agent_id);
  hello->set_protocol_version(kProtocolVersion);
  hello->set_agent_version("0.1.0");
  if (!stream->Write(helloMessage)) throw std::runtime_error("cannot send hello");

  v1::ServerMessage serverMessage;
  if (!stream->Read(&serverMessage) || !serverMessage.has_hello_ack() ||
      !serverMessage.hello_ack().accepted()) {
    const auto reason = serverMessage.has_hello_ack() ? serverMessage.hello_ack().message() : "missing hello ACK";
    // Authentication and protocol rejection are not transient; retrying only
    // produces an unbounded reconnect loop against a permanent configuration
    // or certificate error.
    fatal_.store(true);
    throw std::runtime_error("registration rejected: " + reason);
  }
  const auto heartbeatInterval = std::chrono::milliseconds(
      std::max(100U, serverMessage.hello_ack().heartbeat_interval_ms()));
  {
    std::lock_guard lock(mutex_);
    session_id_ = serverMessage.hello_ack().session_id();
    clearPendingResultsLocked();
  }
  LIVENESS_INFO("Agent registered with session ", session_id_);

  v1::ClientMessage initialSnapshot;
  {
    std::lock_guard lock(mutex_);
    *initialSnapshot.mutable_group_snapshot() = snapshotLocked();
    // The initial snapshot supersedes any snapshot queued while disconnected.
    pending_snapshot_.reset();
  }
  if (!stream->Write(initialSnapshot)) throw std::runtime_error("cannot send group snapshot");

  std::atomic<std::uint64_t> acknowledgedRevision{0};
  std::atomic<bool> invalidSnapshot{false};
  std::thread reader([&] {
    v1::ServerMessage message;
    while (!stopping_.load() && stream->Read(&message)) {
      if (message.has_group_snapshot_ack()) {
        const auto& ack = message.group_snapshot_ack();
        if (!ack.accepted()) {
          if (!ack.error().empty()) {
            LIVENESS_ERROR("Snapshot rejected: ", ack.error());
          }
          for (const auto& group : ack.groups()) {
            LIVENESS_ERROR("Group rejected: ", group.group_name(), ": ", group.error());
          }
          invalidSnapshot.store(true);
          break;
        } else if (ack.revision() >= acknowledgedRevision.load()) {
          acknowledgedRevision.store(ack.revision());
          std::lock_guard lock(mutex_);
          if (ack.revision() == revision_) {
            reporting_.store(true);
            LIVENESS_INFO("Group snapshot revision ", ack.revision(), " accepted");
          }
        }
      } else if (message.has_result_ack()) {
        const auto& ack = message.result_ack();
        LIVENESS_DEBUG("Result batch ", ack.sequence(), ": ",
                       ack.accepted(), " accepted, ", ack.rejected(), " rejected");
        for (const auto& rejection : ack.rejections()) {
          LIVENESS_WARN("Result rejected: group=", rejection.group_name(),
                        " target=", rejection.target_id(),
                        " result=", rejection.result_id(), ": ", rejection.error());
        }
      } else if (message.has_fatal_error()) {
        LIVENESS_ERROR("Server closed session: ", message.fatal_error());
        fatal_.store(true);
        break;
      }
    }
    broken_.store(true);
    reporting_.store(false);
    wakeup_.notify_all();
  });

  auto nextHeartbeat = Clock::now() + heartbeatInterval;
  std::uint64_t sequence = 0;
  while (!stopping_.load() && !broken_.load() && !invalidSnapshot.load()) {
    v1::ClientMessage outgoing;
    bool shouldWrite = false;
    {
      std::unique_lock lock(mutex_);
      wakeup_.wait_until(lock, nextHeartbeat, [&] {
        return stopping_.load() || broken_.load() || pending_snapshot_.has_value() ||
               (reporting_.load() && !pending_results_.empty());
      });
      if (stopping_.load() || broken_.load()) break;
      if (pending_snapshot_) {
        *outgoing.mutable_group_snapshot() = *pending_snapshot_;
        pending_snapshot_.reset();
        shouldWrite = true;
      } else if (reporting_.load() && !pending_results_.empty()) {
        auto* batch = outgoing.mutable_result_batch();
        batch->set_session_id(session_id_);
        batch->set_sequence(++sequence);
        const auto count = std::min(config_.result_batch_size, pending_results_.size());
        for (std::size_t i = 0; i < count; ++i) {
          *batch->add_results() = std::move(pending_results_.front());
          pending_results_.pop_front();
        }
        shouldWrite = true;
      } else if (Clock::now() >= nextHeartbeat) {
        outgoing.mutable_heartbeat()->set_sent_at_unix_ms(unixTimeMs());
        shouldWrite = true;
        nextHeartbeat = Clock::now() + heartbeatInterval;
      }
    }
    if (shouldWrite && !stream->Write(outgoing)) {
      broken_.store(true);
      reporting_.store(false);
      context.TryCancel();
      wakeup_.notify_all();
      break;
    }
  }

  if (invalidSnapshot.load()) {
    // The server rejected the complete snapshot: retrying the same unchanged
    // configuration can never succeed. Surface it as a fatal error so the
    // process exits and systemd reports the broken configuration.
    fatal_.store(true);
  }
  stream->WritesDone();
  if (reader.joinable()) reader.join();
  const auto status = stream->Finish();
  if (!status.ok() && !stopping_.load()) {
    LIVENESS_WARN("gRPC stream closed: ", status.error_code(), ": ", status.error_message());
    if (status.error_code() == grpc::StatusCode::INVALID_ARGUMENT ||
        status.error_code() == grpc::StatusCode::UNAUTHENTICATED ||
        status.error_code() == grpc::StatusCode::PERMISSION_DENIED) {
      fatal_.store(true);
    }
  }
}

void AgentClient::stop() {
  if (stopping_.exchange(true)) return;
  reporting_.store(false);
  broken_.store(true);
  {
    std::lock_guard lock(mutex_);
    if (active_context_ != nullptr) active_context_->TryCancel();
  }
  wakeup_.notify_all();
}

void AgentClient::updateGroups(std::vector<v1::Group> groups) {
  std::lock_guard lock(mutex_);
  groups_ = std::move(groups);
  ++revision_;
  reporting_.store(false);
  clearPendingResultsLocked();
  pending_snapshot_ = snapshotLocked();
  wakeup_.notify_all();
}

v1::GroupSnapshot AgentClient::snapshotLocked() const {
  v1::GroupSnapshot snapshot;
  snapshot.set_revision(revision_);
  for (const auto& group : groups_) *snapshot.add_groups() = group;
  return snapshot;
}

void AgentClient::clearPendingResultsLocked() { pending_results_.clear(); }

void AgentClient::publishResults(const std::vector<v1::ProbeResult>& results) {
  if (!reporting_.load() || stopping_.load()) return;
  std::lock_guard lock(mutex_);
  if (!reporting_.load()) return;
  for (const auto& result : results) {
    if (result.group_revision() != revision_) continue;
    while (pending_results_.size() >= config_.max_pending_results) pending_results_.pop_front();
    pending_results_.push_back(result);
  }
  wakeup_.notify_all();
}

}  // namespace liveness::agent
