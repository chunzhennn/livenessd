#pragma once

#include <string>
#include <string_view>

#include "common/error.h"

namespace liveness {

struct ParsedUrl {
  bool tls{false};
  std::string host;
  std::string port;
  std::string target;
  bool ipv6{false};
};

// Parses an absolute HTTP(S) URL. The host may be a DNS name, an IPv4 address,
// or a bracketed IPv6 address. Userinfo and fragments are rejected.
Result<ParsedUrl> parseHttpUrl(std::string_view url);

}  // namespace liveness
