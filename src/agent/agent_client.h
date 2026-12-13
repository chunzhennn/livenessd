#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "common/config.h"
#include "liveness.grpc.pb.h"

namespace liveness::agent {

class AgentClient {
 public:
  explicit AgentClient(AgentConfig config);
  ~AgentClient();

  void run();
  void stop();
  void updateGroups(std::vector<v1::Group> groups);
  void publishResults(const std::vector<v1::ProbeResult>& results);
  bool fatal() const noexcept { return fatal_.load(); }

 private:
  std::shared_ptr<grpc::Channel> createChannel() const;
  void runConnection(const std::shared_ptr<grpc::Channel>& channel);
  void clearPendingResultsLocked();
  v1::GroupSnapshot snapshotLocked() const;

  AgentConfig config_;
  std::atomic<bool> stopping_{false};
  std::atomic<bool> broken_{false};
  std::atomic<bool> fatal_{false};
  std::atomic<bool> reporting_{false};

  mutable std::mutex mutex_;
  std::condition_variable wakeup_;
  std::vector<v1::Group> groups_;
  std::uint64_t revision_{1};
  std::optional<v1::GroupSnapshot> pending_snapshot_;
  std::deque<v1::ProbeResult> pending_results_;
  std::string session_id_;
  grpc::ClientContext* active_context_{nullptr};
};

}  // namespace liveness::agent
