#pragma once

#include <utility>

namespace liveness {

template <typename Function>
class ScopeExit {
 public:
  explicit ScopeExit(Function function) : function_(std::move(function)) {}
  ~ScopeExit() { function_(); }
  ScopeExit(const ScopeExit&) = delete;
  ScopeExit& operator=(const ScopeExit&) = delete;

 private:
  Function function_;
};

template <typename Function>
ScopeExit<Function> onScopeExit(Function function) {
  return ScopeExit<Function>(std::move(function));
}

}  // namespace liveness
