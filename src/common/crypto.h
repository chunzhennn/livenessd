#pragma once

#include <string>

namespace liveness {

std::string hmacSha256Hex(const std::string& secret, const std::string& body);

}  // namespace liveness
