#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <string_view>

#include "server/webhook.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

liveness::WebhookConfig config() {
  liveness::WebhookConfig value;
  value.url = "https://hooks.example.test/events";
  value.timeout_ms = 100;
  value.max_attempts = 3;
  value.initial_backoff_ms = 1;
  value.max_backoff_ms = 5;
  value.queue_capacity = 10;
  return value;
}

liveness::Event event(std::string id) {
  liveness::Event value;
  value.id = std::move(id);
  value.type = "target.down";
  value.agent_id = "agent";
  value.group_name = "group";
  value.target_id = "target";
  value.old_state = "UP";
  value.new_state = "DOWN";
  return value;
}

template <typename Predicate>
void waitFor(Predicate predicate) {
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  while (!predicate()) {
    if (std::chrono::steady_clock::now() >= deadline) throw std::runtime_error("timed out waiting for webhook");
    std::this_thread::sleep_for(1ms);
  }
}

void retriesThenSucceeds() {
  std::atomic<int> calls{0};
  auto sender = [&](const liveness::WebhookConfig&, const liveness::Event&,
                    std::string_view) -> liveness::Result<void> {
    ++calls;
    if (calls.load() < 3) {
      return liveness::failVoid(liveness::ErrorCode::unavailable, "temporary");
    }
    return {};
  };
  liveness::server::WebhookDispatcher dispatcher({config()}, sender);
  dispatcher.publish({event("one")});
  waitFor([&] { return dispatcher.delivered() == 1; });
  CHECK_EQ(calls.load(), 3);
  CHECK_EQ(dispatcher.failed(), 0U);
}

void senderExceptionIsRetriedAndCounted() {
  std::atomic<int> calls{0};
  auto sender = [&](const liveness::WebhookConfig&, const liveness::Event&,
                    std::string_view) -> liveness::Result<void> {
    if (++calls < 2) throw std::runtime_error("sender bug");
    return {};
  };
  liveness::server::WebhookDispatcher dispatcher({config()}, sender);
  dispatcher.publish({event("throwing")});
  waitFor([&] { return dispatcher.delivered() == 1; });
  CHECK_EQ(calls.load(), 2);
}

void queueCoalescesSameEntity() {
  std::mutex mutex;
  std::condition_variable wakeup;
  bool release = false;
  bool started = false;
  std::vector<std::string> deliveredBodies;
  auto sender = [&](const liveness::WebhookConfig&, const liveness::Event&,
                    std::string_view body) -> liveness::Result<void> {
    {
      std::unique_lock lock(mutex);
      started = true;
      wakeup.notify_all();
      wakeup.wait(lock, [&] { return release; });
    }
    deliveredBodies.emplace_back(body);
    return {};
  };
  auto settings = config();
  settings.queue_capacity = 1;
  liveness::server::WebhookDispatcher dispatcher({settings}, sender);
  dispatcher.publish({event("first")});
  {
    std::unique_lock lock(mutex);
    wakeup.wait(lock, [&] { return started; });
  }
  dispatcher.publish({event("second")});
  dispatcher.publish({event("third")});
  CHECK_EQ(dispatcher.dropped(), 1U);
  {
    std::lock_guard lock(mutex);
    release = true;
  }
  wakeup.notify_all();
  waitFor([&] { return dispatcher.delivered() == 2; });
  CHECK_TRUE(deliveredBodies.back().find("third") != std::string::npos);
  dispatcher.stop();
}

}  // namespace

int main() {
  return test::run({
      {"webhook retries then succeeds", retriesThenSucceeds},
      {"sender exception is retried and counted", senderExceptionIsRetriedAndCounted},
      {"webhook queue coalesces same entity", queueCoalescesSameEntity},
  });
}
