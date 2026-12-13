#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "liveness.pb.h"

namespace liveness {

class Scheduler {
 public:
  using ResultCallback = std::function<void(std::vector<v1::ProbeResult>)>;

  explicit Scheduler(ResultCallback callback);
  ~Scheduler();

  Scheduler(const Scheduler&) = delete;
  Scheduler& operator=(const Scheduler&) = delete;
  Scheduler(Scheduler&&) = delete;
  Scheduler& operator=(Scheduler&&) = delete;

  void Start();
  void Stop();

  // Replaces the desired snapshot. Unchanged group definitions keep their
  // existing schedule; changed definitions take effect on the next round.
  void UpdateGroups(const std::vector<v1::Group>& groups, std::uint64_t revision);

  std::uint64_t skippedRounds() const noexcept;
  std::uint64_t skippedRounds(const std::string& group_name) const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace liveness
