#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <string_view>

#include "common/config.h"
#include "common/error.h"
#include "common/model.h"

namespace liveness::server {

class WebhookDispatcher {
 public:
  using SendFunction = std::function<Result<void>(const WebhookConfig&, const Event&,
                                                   std::string_view body)>;

  explicit WebhookDispatcher(std::vector<WebhookConfig> configs);
  WebhookDispatcher(std::vector<WebhookConfig> configs, SendFunction sender);
  ~WebhookDispatcher();

  void publish(const std::vector<Event>& events);
  void stop();

  std::size_t queued() const;
  std::uint64_t delivered() const;
  std::uint64_t failed() const;
  std::uint64_t dropped() const;

 private:
  struct PendingEvent {
    Event event;
    std::string body;
    std::uint32_t attempt{0};
  };

  void worker(std::size_t index);
  static Result<void> send(const WebhookConfig& config, const Event& event,
                           std::string_view body);

  std::vector<WebhookConfig> configs_;
  SendFunction sender_;
  mutable std::mutex mutex_;
  std::condition_variable wakeup_;
  std::vector<std::deque<PendingEvent>> queues_;
  std::vector<std::thread> workers_;
  bool stopping_{false};
  std::uint64_t delivered_{0};
  std::uint64_t failed_{0};
  std::uint64_t dropped_{0};
};

}  // namespace liveness::server
