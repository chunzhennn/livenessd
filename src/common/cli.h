#pragma once

#include <iostream>
#include <stdexcept>
#include <string>

namespace liveness {

struct CommandLine {
  std::string config_path;
  bool check_config{false};
  bool help{false};
};

inline CommandLine parseCommandLine(int argc, char** argv, const char* program) {
  CommandLine result;
  for (int i = 1; i < argc; ++i) {
    const std::string argument = argv[i];
    if (argument == "--config" && i + 1 < argc) {
      result.config_path = argv[++i];
    } else if (argument == "--check-config") {
      result.check_config = true;
    } else if (argument == "--help" || argument == "-h") {
      result.help = true;
    } else {
      throw std::runtime_error("unknown or incomplete argument: " + argument);
    }
  }
  if (result.help) {
    std::cout << "Usage: " << program << " --config PATH [--check-config]\n";
    return result;
  }
  if (result.config_path.empty()) {
    throw std::runtime_error("--config is required; use --help for usage");
  }
  return result;
}

}  // namespace liveness
