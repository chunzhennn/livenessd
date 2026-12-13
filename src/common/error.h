#pragma once

#include <expected>
#include <string>
#include <utility>

namespace liveness {

// Stable, coarse-grained error categories for API boundaries. Human-readable
// detail lives in Error::message; callers should branch on code, not text.
enum class ErrorCode {
  invalid_argument,
  unauthenticated,
  permission_denied,
  not_found,
  conflict,
  unavailable,
  timeout,
  protocol_error,
  internal,
};

struct Error {
  ErrorCode code{ErrorCode::internal};
  std::string message;
};

template <typename T>
using Result = std::expected<T, Error>;

template <typename T>
Result<T> fail(ErrorCode code, std::string message) {
  return std::unexpected(Error{code, std::move(message)});
}

inline Result<void> failVoid(ErrorCode code, std::string message) {
  return std::unexpected(Error{code, std::move(message)});
}

}  // namespace liveness
