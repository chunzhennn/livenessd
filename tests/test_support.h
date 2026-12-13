#pragma once

#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#define CHECK_TRUE(condition)                                                                    \
  do {                                                                                           \
    if (!(condition)) throw std::runtime_error(std::string(__FILE__) + ":" +                   \
                                               std::to_string(__LINE__) + ": check failed: " + #condition); \
  } while (false)

#define CHECK_EQ(left, right) CHECK_TRUE((left) == (right))

namespace test {

inline int run(const std::vector<std::pair<std::string, std::function<void()>>>& tests) {
  int failures = 0;
  for (const auto& [name, function] : tests) {
    try {
      function();
      std::cout << "[PASS] " << name << '\n';
    } catch (const std::exception& error) {
      ++failures;
      std::cerr << "[FAIL] " << name << ": " << error.what() << '\n';
    }
  }
  return failures == 0 ? 0 : 1;
}

}  // namespace test
