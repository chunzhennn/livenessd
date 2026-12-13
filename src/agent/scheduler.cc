#include "agent/scheduler.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <utility>

#include "agent/probe.h"
#include "common/validation.h"

namespace liveness {
namespace {

using Clock = std::chrono::steady_clock;

struct GroupConfig {
  v1::Group group;
  std::uint64_t revision{0};
};

class GroupRuntime {
 public:
  GroupRuntime(GroupConfig config, Scheduler::ResultCallback callback)
      : config_(std::make_shared<const GroupConfig>(std::move(config))), callback_(std::move(callback)) {}

  ~GroupRuntime() {
    requestStop();
    join();
  }

  GroupRuntime(const GroupRuntime&) = delete;
  GroupRuntime& operator=(const GroupRuntime&) = delete;

  void start() {
    std::lock_guard lock(mutex_);
    if (thread_.joinable()) return;
    stopping_ = false;
    thread_ = std::thread([this] { run(); });
  }

  void requestStop() noexcept {
    {
      std::lock_guard lock(mutex_);
      stopping_ = true;
    }
    condition_.notify_all();
  }

  void join() noexcept {
    std::lock_guard join_lock(join_mutex_);
    if (thread_.joinable()) {
      if (thread_.get_id() == std::this_thread::get_id()) {
        // A callback must not cause self-join. Stop() joins this thread when the
        // caller returns to the scheduler's owning thread.
        return;
      }
      thread_.join();
    }
  }

  void update(GroupConfig config) {
    std::atomic_store_explicit(&config_, std::make_shared<const GroupConfig>(std::move(config)),
                               std::memory_order_release);
    generation_.fetch_add(1, std::memory_order_release);
    condition_.notify_all();
  }

  void updateRevision(std::uint64_t revision) {
    auto current = std::atomic_load_explicit(&config_, std::memory_order_acquire);
    if (current->revision == revision) return;
    auto updated = std::make_shared<GroupConfig>(*current);
    updated->revision = revision;
    std::atomic_store_explicit(&config_, std::shared_ptr<const GroupConfig>(std::move(updated)),
                               std::memory_order_release);
  }

  v1::Group group() const {
    return std::atomic_load_explicit(&config_, std::memory_order_acquire)->group;
  }

  std::uint64_t skipped() const noexcept { return skipped_.load(std::memory_order_relaxed); }

 private:
  void run() noexcept {
    std::unique_lock lock(mutex_);
    auto next_run = Clock::now();
    while (!stopping_) {
      const auto generation = generation_.load(std::memory_order_acquire);
      const auto config = std::atomic_load_explicit(&config_, std::memory_order_acquire);
      lock.unlock();
      runRound(*config);
      lock.lock();
      if (stopping_) break;

      const auto now = Clock::now();
      if (generation_.load(std::memory_order_acquire) != generation) {
        next_run = now;
        continue;
      }
      const auto interval = std::chrono::milliseconds(std::max<std::uint32_t>(1, config->group.interval_ms()));
      next_run += interval;
      while (next_run <= now) {
        skipped_.fetch_add(1, std::memory_order_relaxed);
        next_run += interval;
      }
      condition_.wait_until(lock, next_run, [&] {
        return stopping_ || generation_.load(std::memory_order_acquire) != generation;
      });
      if (!stopping_ && generation_.load(std::memory_order_acquire) != generation) {
        next_run = Clock::now();
      }
    }
  }

  void runRound(const GroupConfig& config) noexcept {
    try {
      const auto count = static_cast<std::size_t>(config.group.targets_size());
      if (count == 0) return;
      std::vector<v1::ProbeResult> results(count);
      const auto worker_count = std::min<std::size_t>(count, config.group.concurrency());
      std::atomic<std::size_t> next{0};
      Prober prober;
      const auto work = [&] {
        for (;;) {
          const std::size_t index = next.fetch_add(1, std::memory_order_relaxed);
          if (index >= count) break;
          results[index] = prober.probe(config.group, config.group.targets(static_cast<int>(index)),
                                        config.revision);
        }
      };
      std::vector<std::thread> workers;
      workers.reserve(worker_count - 1);
      try {
        // The group coordinator participates too, so its scheduling thread plus
        // these workers never exceed the configured group concurrency.
        for (std::size_t i = 1; i < worker_count; ++i) workers.emplace_back(work);
      } catch (...) {
        for (auto& worker : workers) {
          if (worker.joinable()) worker.join();
        }
        return;
      }
      work();
      for (auto& worker : workers) worker.join();
      if (callback_) callback_(std::move(results));
    } catch (...) {
      // Probe and callback failures cannot be allowed to terminate a scheduling
      // thread. Individual probe errors are normally carried in ProbeResult.
    }
  }

  std::atomic<std::shared_ptr<const GroupConfig>> config_;
  Scheduler::ResultCallback callback_;
  std::mutex mutex_;
  std::mutex join_mutex_;
  std::condition_variable condition_;
  bool stopping_{true};
  std::thread thread_;
  std::atomic<std::uint64_t> generation_{0};
  std::atomic<std::uint64_t> skipped_{0};
};

}  // namespace

struct Scheduler::Impl {
  explicit Impl(ResultCallback callback) : callback(std::move(callback)) {}
  ~Impl() { stop(); }

  void start() {
    std::lock_guard lock(mutex);
    if (running) return;
    running = true;
    for (auto& [name, runtime] : runtimes) {
      (void)name;
      runtime->start();
    }
  }

  void stop() noexcept {
    std::vector<std::shared_ptr<GroupRuntime>> snapshot;
    {
      std::lock_guard lock(mutex);
      if (!running && runtimes.empty()) return;
      running = false;
      snapshot.reserve(runtimes.size());
      for (const auto& [name, runtime] : runtimes) {
        (void)name;
        snapshot.push_back(runtime);
      }
    }
    for (const auto& runtime : snapshot) runtime->requestStop();
    for (const auto& runtime : snapshot) runtime->join();
  }

  void update(const std::vector<v1::Group>& groups, std::uint64_t revision) {
    std::vector<std::shared_ptr<GroupRuntime>> removed;
    {
      std::lock_guard lock(mutex);
      std::set<std::string> desired;
      for (const auto& group : groups) {
        if (!desired.insert(group.name()).second) continue;
        auto found = runtimes.find(group.name());
        if (found == runtimes.end()) {
          auto runtime = std::make_shared<GroupRuntime>(GroupConfig{group, revision}, callback);
          runtimes.emplace(group.name(), runtime);
          if (running) runtime->start();
        } else if (!sameGroupDefinition(found->second->group(), group)) {
          found->second->update(GroupConfig{group, revision});
        } else {
          found->second->updateRevision(revision);
        }
      }
      for (auto it = runtimes.begin(); it != runtimes.end();) {
        if (desired.count(it->first) == 0) {
          removed.push_back(it->second);
          it = runtimes.erase(it);
        } else {
          ++it;
        }
      }
    }
    for (const auto& runtime : removed) runtime->requestStop();
    for (const auto& runtime : removed) runtime->join();
  }

  mutable std::mutex mutex;
  bool running{false};
  ResultCallback callback;
  std::map<std::string, std::shared_ptr<GroupRuntime>> runtimes;
};

Scheduler::Scheduler(ResultCallback callback) : impl_(std::make_unique<Impl>(std::move(callback))) {}
Scheduler::~Scheduler() = default;
void Scheduler::Start() { impl_->start(); }
void Scheduler::Stop() { impl_->stop(); }
void Scheduler::UpdateGroups(const std::vector<v1::Group>& groups, std::uint64_t revision) {
  impl_->update(groups, revision);
}

std::uint64_t Scheduler::skippedRounds() const noexcept {
  std::lock_guard lock(impl_->mutex);
  std::uint64_t total = 0;
  for (const auto& [name, runtime] : impl_->runtimes) {
    (void)name;
    total += runtime->skipped();
  }
  return total;
}

std::uint64_t Scheduler::skippedRounds(const std::string& group_name) const noexcept {
  std::lock_guard lock(impl_->mutex);
  const auto found = impl_->runtimes.find(group_name);
  return found == impl_->runtimes.end() ? 0 : found->second->skipped();
}

}  // namespace liveness
