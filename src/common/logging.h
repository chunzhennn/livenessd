#pragma once

#include <atomic>
#include <chrono>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string_view>

namespace liveness {

enum class LogLevel { debug, info, warning, error };

inline std::mutex& logMutex() {
  static std::mutex mutex;
  return mutex;
}

inline std::atomic<LogLevel>& minimumLogLevel() {
  static std::atomic<LogLevel> level{LogLevel::info};
  return level;
}

inline const char* toString(LogLevel level) {
  switch (level) {
    case LogLevel::debug: return "DEBUG";
    case LogLevel::info: return "INFO";
    case LogLevel::warning: return "WARN";
    case LogLevel::error: return "ERROR";
  }
  return "UNKNOWN";
}

inline void log(LogLevel level, std::string_view message) {
  if (level < minimumLogLevel().load()) return;
  const auto now = std::chrono::system_clock::now();
  const auto time = std::chrono::system_clock::to_time_t(now);
  std::tm tm{};
  gmtime_r(&time, &tm);
  std::lock_guard lock(logMutex());
  auto& stream = level == LogLevel::error ? std::cerr : std::cout;
  stream << std::put_time(&tm, "%Y-%m-%dT%H:%M:%SZ") << ' '
         << toString(level) << ' ' << message << std::endl;
}

template <typename... Args>
inline void logArgs(LogLevel level, Args&&... args) {
  std::ostringstream stream;
  (stream << ... << std::forward<Args>(args));
  log(level, stream.str());
}

}  // namespace liveness

#define LIVENESS_DEBUG(...) ::liveness::logArgs(::liveness::LogLevel::debug, __VA_ARGS__)
#define LIVENESS_INFO(...) ::liveness::logArgs(::liveness::LogLevel::info, __VA_ARGS__)
#define LIVENESS_WARN(...) ::liveness::logArgs(::liveness::LogLevel::warning, __VA_ARGS__)
#define LIVENESS_ERROR(...) ::liveness::logArgs(::liveness::LogLevel::error, __VA_ARGS__)
