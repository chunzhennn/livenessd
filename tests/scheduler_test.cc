#include "agent/probe.h"
#include "agent/scheduler.h"
#include "test_support.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
using namespace liveness;

class Socket {
 public:
  explicit Socket(int fd = -1) noexcept : fd_(fd) {}
  ~Socket() {
    if (fd_ >= 0) (void)::close(fd_);
  }
  Socket(const Socket&) = delete;
  Socket& operator=(const Socket&) = delete;

  int get() const noexcept { return fd_; }
  int release() noexcept {
    const int result = fd_;
    fd_ = -1;
    return result;
  }

 private:
  int fd_;
};

class LocalHttpServer {
 public:
  LocalHttpServer() : started_(Clock::now()) {
    Socket listener(::socket(AF_INET, SOCK_STREAM, 0));
    if (listener.get() < 0) throw std::runtime_error("failed to create HTTP listener");
    int enabled = 1;
    (void)::setsockopt(listener.get(), SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled));

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (::bind(listener.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
      throw std::runtime_error("failed to bind HTTP listener");
    }
    if (::listen(listener.get(), 32) != 0) throw std::runtime_error("failed to listen for HTTP requests");
    socklen_t address_size = sizeof(address);
    if (::getsockname(listener.get(), reinterpret_cast<sockaddr*>(&address), &address_size) != 0) {
      throw std::runtime_error("failed to obtain HTTP listener port");
    }
    port_ = ntohs(address.sin_port);
    listener_ = listener.release();
    accept_thread_ = std::thread([this] { acceptLoop(); });
  }

  ~LocalHttpServer() { stop(); }

  std::string url(const std::string& path) const {
    return "http://127.0.0.1:" + std::to_string(port_) + path;
  }

  std::uint64_t requests() const noexcept { return requests_.load(); }
  int maximumActive() const noexcept { return maximum_active_.load(); }

  std::int64_t firstRequestMs() const noexcept { return first_request_ms_.load(); }

  std::int64_t elapsedMs() const noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started_).count();
  }

 private:
  void stop() noexcept {
    if (stopping_.exchange(true)) return;
    if (accept_thread_.joinable()) accept_thread_.join();
    if (listener_ >= 0) {
      (void)::close(listener_);
      listener_ = -1;
    }
    for (auto& worker : workers_) {
      if (worker.joinable()) worker.join();
    }
  }

  void acceptLoop() noexcept {
    while (!stopping_.load()) {
      pollfd descriptor{};
      descriptor.fd = listener_;
      descriptor.events = POLLIN;
      const int ready = ::poll(&descriptor, 1, 50);
      if (ready < 0) {
        if (errno == EINTR) continue;
        break;
      }
      if (ready == 0) continue;
      if ((descriptor.revents & POLLIN) == 0) break;
      const int client = ::accept(listener_, nullptr, nullptr);
      if (client < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
        break;
      }
      try {
        workers_.emplace_back([this, client] { serve(client); });
      } catch (...) {
        (void)::close(client);
        break;
      }
    }
  }

  void serve(int client_fd) noexcept {
    Socket client(client_fd);
    timeval receive_timeout{};
    receive_timeout.tv_sec = 1;
    (void)::setsockopt(client.get(), SOL_SOCKET, SO_RCVTIMEO, &receive_timeout, sizeof(receive_timeout));
    std::string request;
    char buffer[2048];
    while (request.find("\r\n\r\n") == std::string::npos && request.size() < 16384) {
      const ssize_t received = ::recv(client.get(), buffer, sizeof(buffer), 0);
      if (received <= 0) return;
      request.append(buffer, static_cast<std::size_t>(received));
    }
    const auto line_end = request.find("\r\n");
    const auto path_begin = request.find(' ');
    const auto path_end = path_begin == std::string::npos ? std::string::npos : request.find(' ', path_begin + 1);
    if (line_end == std::string::npos || path_begin == std::string::npos || path_end == std::string::npos ||
        path_end > line_end) {
      return;
    }
    const std::string path = request.substr(path_begin + 1, path_end - path_begin - 1);
    requests_.fetch_add(1);
    const auto elapsed = elapsedMs();
    std::int64_t unset = -1;
    (void)first_request_ms_.compare_exchange_strong(unset, elapsed);

    const int active = active_.fetch_add(1) + 1;
    int observed_maximum = maximum_active_.load();
    while (observed_maximum < active &&
           !maximum_active_.compare_exchange_weak(observed_maximum, active)) {
    }
    if (path == "/slow") {
      std::this_thread::sleep_for(250ms);
    } else if (path == "/hold") {
      std::this_thread::sleep_for(80ms);
    }
    const std::string status = path == "/fail" ? "500 Internal Server Error" : "200 OK";
    const std::string response = "HTTP/1.1 " + status + "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    (void)::send(client.get(), response.data(), response.size(), MSG_NOSIGNAL);
    active_.fetch_sub(1);
  }

  const Clock::time_point started_;
  int listener_{-1};
  std::uint16_t port_{0};
  std::atomic<bool> stopping_{false};
  std::atomic<std::uint64_t> requests_{0};
  std::atomic<int> active_{0};
  std::atomic<int> maximum_active_{0};
  std::atomic<std::int64_t> first_request_ms_{-1};
  std::thread accept_thread_;
  std::vector<std::thread> workers_;
};

class ResultCollector {
 public:
  Scheduler::ResultCallback callback() {
    return [this](std::vector<v1::ProbeResult> results) {
      const int active = callbacks_active_.fetch_add(1) + 1;
      int maximum = maximum_callbacks_.load();
      while (maximum < active && !maximum_callbacks_.compare_exchange_weak(maximum, active)) {
      }
      {
        std::lock_guard lock(mutex_);
        batches_.push_back(std::move(results));
      }
      condition_.notify_all();
      callbacks_active_.fetch_sub(1);
    };
  }

  bool waitForBatches(std::size_t count, std::chrono::milliseconds timeout = 2000ms) {
    std::unique_lock lock(mutex_);
    return condition_.wait_for(lock, timeout, [&] { return batches_.size() >= count; });
  }

  bool waitForRevision(std::uint64_t revision, std::chrono::milliseconds timeout = 2000ms) {
    std::unique_lock lock(mutex_);
    return condition_.wait_for(lock, timeout, [&] {
      return std::any_of(batches_.begin(), batches_.end(), [&](const auto& batch) {
        return !batch.empty() && static_cast<std::uint64_t>(batch.front().group_revision()) == revision;
      });
    });
  }

  std::vector<std::vector<v1::ProbeResult>> snapshot() const {
    std::lock_guard lock(mutex_);
    return batches_;
  }

  int maximumCallbacks() const noexcept { return maximum_callbacks_.load(); }

 private:
  mutable std::mutex mutex_;
  std::condition_variable condition_;
  std::vector<std::vector<v1::ProbeResult>> batches_;
  std::atomic<int> callbacks_active_{0};
  std::atomic<int> maximum_callbacks_{0};
};

v1::Target httpTarget(const std::string& id, const std::string& url, std::uint32_t timeout_ms = 1000) {
  v1::Target target;
  target.set_id(id);
  target.set_type(v1::HTTP);
  target.set_url(url);
  target.set_timeout_ms(timeout_ms);
  target.set_expected_status_min(200);
  target.set_expected_status_max(299);
  target.set_verify_tls(true);
  return target;
}

v1::Group oneTargetGroup(const std::string& name, const v1::Target& target) {
  v1::Group group;
  group.set_name(name);
  group.set_interval_ms(80);
  group.set_concurrency(1);
  group.set_timeout_ms(1000);
  *group.add_targets() = target;
  return group;
}

bool waitUntil(const std::function<bool()>& predicate, std::chrono::milliseconds timeout = 2000ms) {
  const auto deadline = Clock::now() + timeout;
  while (Clock::now() < deadline) {
    if (predicate()) return true;
    std::this_thread::sleep_for(5ms);
  }
  return predicate();
}

void probeStatusAndTimeout() {
  LocalHttpServer server;
  Prober prober;

  const auto ok = prober.probe(httpTarget("ok", server.url("/ok")), "probe-group", 41, 1000);
  CHECK_TRUE(ok.up());
  CHECK_TRUE(ok.error().empty());
  CHECK_EQ(ok.group_name(), "probe-group");
  CHECK_EQ(ok.group_revision(), 41U);
  CHECK_EQ(ok.target_id(), "ok");
  CHECK_TRUE(!ok.result_id().empty());

  const auto failed = prober.probe(httpTarget("failed", server.url("/fail")), "probe-group", 41, 1000);
  CHECK_TRUE(!failed.up());
  CHECK_TRUE(failed.error().find("500") != std::string::npos);

  const auto timeout = prober.probe(httpTarget("timeout", server.url("/slow"), 50), "probe-group", 41, 1000);
  CHECK_TRUE(!timeout.up());
  CHECK_TRUE(!timeout.error().empty());
  CHECK_TRUE(timeout.duration_ms() < 2000.0);
}

void schedulerImmediateConcurrencyAndIdempotence() {
  LocalHttpServer server;
  ResultCollector collector;
  Scheduler scheduler(collector.callback());

  v1::Group group;
  group.set_name("scheduled");
  group.set_interval_ms(120);
  group.set_concurrency(2);
  group.set_timeout_ms(1000);
  for (int i = 0; i < 4; ++i) {
    *group.add_targets() = httpTarget("target-" + std::to_string(i), server.url("/hold"));
  }
  scheduler.UpdateGroups({group}, 73);

  const auto before_start = server.elapsedMs();
  scheduler.Start();
  scheduler.Start();
  CHECK_TRUE(waitUntil([&] { return server.firstRequestMs() >= 0; }, 500ms));
  CHECK_TRUE(server.firstRequestMs() - before_start < 500);
  CHECK_TRUE(waitUntil([&] { return server.maximumActive() >= 2; }));
  CHECK_TRUE(collector.waitForBatches(1));
  CHECK_TRUE(waitUntil([&] { return server.requests() >= 8; }));

  const auto batches = collector.snapshot();
  CHECK_TRUE(!batches.empty());
  CHECK_EQ(batches.front().size(), 4U);
  for (const auto& result : batches.front()) {
    CHECK_EQ(result.group_name(), "scheduled");
    CHECK_EQ(result.group_revision(), 73U);
    CHECK_TRUE(result.target_id().rfind("target-", 0) == 0);
    CHECK_TRUE(result.up());
  }
  CHECK_TRUE(server.maximumActive() <= 2);
  CHECK_EQ(collector.maximumCallbacks(), 1);

  scheduler.Stop();
  scheduler.Stop();
  const auto after_stop = server.requests();
  std::this_thread::sleep_for(250ms);
  CHECK_EQ(server.requests(), after_stop);
}

void schedulerUpdateAndDelete() {
  LocalHttpServer server;
  ResultCollector collector;
  Scheduler scheduler(collector.callback());

  const auto initial = oneTargetGroup("mutable", httpTarget("old-target", server.url("/ok")));
  scheduler.UpdateGroups({initial}, 10);
  scheduler.Start();
  CHECK_TRUE(collector.waitForRevision(10));

  const auto updated = oneTargetGroup("mutable", httpTarget("new-target", server.url("/fail")));
  scheduler.UpdateGroups({updated}, 11);
  CHECK_TRUE(collector.waitForRevision(11));

  const auto batches = collector.snapshot();
  const auto new_round = std::find_if(batches.begin(), batches.end(), [](const auto& batch) {
    return !batch.empty() && batch.front().group_revision() == 11;
  });
  CHECK_TRUE(new_round != batches.end());
  for (auto it = new_round; it != batches.end(); ++it) {
    CHECK_EQ(it->size(), 1U);
    CHECK_EQ(it->front().group_name(), "mutable");
    CHECK_EQ(it->front().group_revision(), 11U);
    CHECK_EQ(it->front().target_id(), "new-target");
    CHECK_TRUE(!it->front().up());
  }

  scheduler.UpdateGroups({}, 12);
  const auto after_delete = server.requests();
  std::this_thread::sleep_for(250ms);
  CHECK_EQ(server.requests(), after_delete);
  scheduler.Stop();
}

}  // namespace

int main() {
  return test::run({
      {"HTTP probe status range and timeout", probeStatusAndTimeout},
      {"Scheduler immediate round, concurrency, and idempotence", schedulerImmediateConcurrencyAndIdempotence},
      {"Scheduler group update and deletion", schedulerUpdateAndDelete},
  });
}
