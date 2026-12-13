#include "server/webhook.h"

#include <algorithm>
#include <chrono>
#include <exception>
#include <random>
#include <utility>

#include "common/logging.h"

namespace liveness::server {

WebhookDispatcher::WebhookDispatcher(std::vector<WebhookConfig> configs)
    : WebhookDispatcher(std::move(configs), &WebhookDispatcher::send) {}

WebhookDispatcher::WebhookDispatcher(std::vector<WebhookConfig> configs, SendFunction sender)
    : configs_(std::move(configs)), sender_(std::move(sender)), queues_(configs_.size()) {
  workers_.reserve(configs_.size());
  try {
    for (std::size_t i = 0; i < configs_.size(); ++i) {
      workers_.emplace_back([this, i] { worker(i); });
    }
  } catch (...) {
    {
      std::lock_guard lock(mutex_);
      stopping_ = true;
    }
    wakeup_.notify_all();
    for (auto& worker : workers_) {
      if (worker.joinable()) worker.join();
    }
    throw;
  }
}

WebhookDispatcher::~WebhookDispatcher() { stop(); }

void WebhookDispatcher::publish(const std::vector<Event>& events) {
  if (events.empty() || configs_.empty()) return;
  std::vector<std::pair<Event, std::string>> serialized;
  serialized.reserve(events.size());
  for (const auto& event : events) serialized.emplace_back(event, event.toJson());

  std::lock_guard lock(mutex_);
  if (stopping_) return;
  for (std::size_t i = 0; i < configs_.size(); ++i) {
    auto& queue = queues_[i];
    for (auto& [event, body] : serialized) {
      PendingEvent pending{event, body, 0};
      if (queue.size() >= configs_[i].queue_capacity) {
        const auto existing = std::find_if(queue.begin(), queue.end(), [&](const PendingEvent& candidate) {
          return candidate.event.entityKey() == event.entityKey();
        });
        if (existing != queue.end()) {
          *existing = std::move(pending);
        }
        ++dropped_;
        continue;
      }
      queue.push_back(std::move(pending));
    }
  }
  wakeup_.notify_all();
}

void WebhookDispatcher::worker(std::size_t index) {
  const auto& config = configs_[index];
  auto& queue = queues_[index];
  while (true) {
    PendingEvent pending;
    {
      std::unique_lock lock(mutex_);
      wakeup_.wait(lock, [&] { return stopping_ || !queue.empty(); });
      if (stopping_) return;
      pending = std::move(queue.front());
      queue.pop_front();
    }

    Result<void> delivered = failVoid(ErrorCode::internal, "webhook sender did not run");
    try {
      delivered = sender_(config, pending.event, pending.body);
    } catch (const std::exception& exception) {
      delivered = failVoid(ErrorCode::internal,
                           std::string("webhook sender threw: ") + exception.what());
    } catch (...) {
      delivered = failVoid(ErrorCode::internal,
                           "webhook sender threw an unknown exception");
    }
    if (delivered) {
      std::lock_guard lock(mutex_);
      ++delivered_;
      continue;
    }

    if (pending.attempt + 1 >= config.max_attempts) {
      {
        std::lock_guard lock(mutex_);
        ++failed_;
      }
      LIVENESS_ERROR("Webhook delivery exhausted for ", pending.event.id, ": ",
                     delivered.error().message);
      continue;
    }

    const auto shift = std::min<std::uint32_t>(pending.attempt, 20);
    const auto factor = static_cast<std::uint64_t>(1) << shift;
    const auto base = std::min<std::uint64_t>(config.max_backoff_ms,
                                               config.initial_backoff_ms * factor);
    static thread_local std::mt19937 generator{std::random_device{}()};
    std::uniform_int_distribution<std::uint64_t> jitter(0, base / 2);
    const auto delay = std::chrono::milliseconds(base + jitter(generator));
    ++pending.attempt;
    {
      std::unique_lock lock(mutex_);
      queue.push_front(std::move(pending));
      wakeup_.wait_for(lock, delay, [&] { return stopping_; });
      if (stopping_) return;
    }
  }
}

void WebhookDispatcher::stop() {
  {
    std::lock_guard lock(mutex_);
    if (stopping_) return;
    stopping_ = true;
  }
  wakeup_.notify_all();
  for (auto& worker : workers_) {
    if (worker.joinable()) worker.join();
  }
}

std::size_t WebhookDispatcher::queued() const {
  std::lock_guard lock(mutex_);
  std::size_t total = 0;
  for (const auto& queue : queues_) total += queue.size();
  return total;
}

std::uint64_t WebhookDispatcher::delivered() const {
  std::lock_guard lock(mutex_);
  return delivered_;
}

std::uint64_t WebhookDispatcher::failed() const {
  std::lock_guard lock(mutex_);
  return failed_;
}

std::uint64_t WebhookDispatcher::dropped() const {
  std::lock_guard lock(mutex_);
  return dropped_;
}

}  // namespace liveness::server
