#include "common/url.h"

#include <arpa/inet.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cctype>

namespace liveness {
namespace {

std::string lowercase(std::string_view value) {
  std::string result(value);
  std::transform(result.begin(), result.end(), result.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return result;
}

bool validIpv6(std::string_view host) {
  std::array<unsigned char, 16> bytes{};
  const std::string text(host);
  return ::inet_pton(AF_INET6, text.c_str(), bytes.data()) == 1;
}

bool containsWhitespaceOrControl(std::string_view value) {
  return std::any_of(value.begin(), value.end(), [](unsigned char c) {
    return std::isspace(c) != 0 || std::iscntrl(c) != 0;
  });
}

}  // namespace

Result<ParsedUrl> parseHttpUrl(std::string_view url) {
  const auto scheme_end = url.find("://");
  if (scheme_end == std::string_view::npos) {
    return fail<ParsedUrl>(ErrorCode::invalid_argument,
                           "URL must include an http:// or https:// scheme");
  }
  const std::string scheme = lowercase(url.substr(0, scheme_end));
  if (scheme != "http" && scheme != "https") {
    return fail<ParsedUrl>(ErrorCode::invalid_argument,
                           "unsupported URL scheme '" + scheme + "'");
  }

  ParsedUrl parsed;
  parsed.tls = scheme == "https";
  const std::size_t authority_begin = scheme_end + 3;
  const std::size_t authority_end = url.find_first_of("/?#", authority_begin);
  const std::string_view authority = url.substr(
      authority_begin, authority_end == std::string_view::npos
                           ? std::string_view::npos
                           : authority_end - authority_begin);
  if (authority.empty() || authority.find('@') != std::string_view::npos ||
      containsWhitespaceOrControl(authority)) {
    return fail<ParsedUrl>(ErrorCode::invalid_argument,
                           "invalid or empty URL authority");
  }
  if (url.find('#', authority_begin) != std::string_view::npos) {
    return fail<ParsedUrl>(ErrorCode::invalid_argument,
                           "URL fragments are not supported");
  }

  std::string_view port;
  if (authority.front() == '[') {
    const auto close = authority.find(']');
    if (close == std::string_view::npos || close == 1) {
      return fail<ParsedUrl>(ErrorCode::invalid_argument,
                             "invalid bracketed IPv6 address");
    }
    parsed.host = std::string(authority.substr(1, close - 1));
    parsed.ipv6 = true;
    if (close + 1 < authority.size()) {
      if (authority[close + 1] != ':') {
        return fail<ParsedUrl>(ErrorCode::invalid_argument,
                               "invalid text after bracketed IPv6 address");
      }
      port = authority.substr(close + 2);
    }
    if (!validIpv6(parsed.host)) {
      return fail<ParsedUrl>(ErrorCode::invalid_argument, "invalid IPv6 address");
    }
  } else {
    if (authority.find('[') != std::string_view::npos ||
        authority.find(']') != std::string_view::npos) {
      return fail<ParsedUrl>(ErrorCode::invalid_argument,
                             "invalid brackets in URL host");
    }
    const auto colon = authority.rfind(':');
    if (colon != std::string_view::npos) {
      if (authority.find(':') != colon) {
        return fail<ParsedUrl>(ErrorCode::invalid_argument,
                               "IPv6 addresses must be enclosed in brackets");
      }
      parsed.host = std::string(authority.substr(0, colon));
      port = authority.substr(colon + 1);
    } else {
      parsed.host = std::string(authority);
    }
  }
  if (parsed.host.empty()) {
    return fail<ParsedUrl>(ErrorCode::invalid_argument, "URL host is empty");
  }

  const bool explicit_port = authority.back() == ':' ||
                             (authority.front() == '[' && authority.find("]:") != std::string_view::npos);
  if (explicit_port && port.empty()) {
    return fail<ParsedUrl>(ErrorCode::invalid_argument, "URL port is empty");
  }
  if (port.empty()) {
    parsed.port = parsed.tls ? "443" : "80";
  } else {
    unsigned int number = 0;
    const auto conversion = std::from_chars(port.data(), port.data() + port.size(), number);
    if (conversion.ec != std::errc{} || conversion.ptr != port.data() + port.size() ||
        number == 0 || number > 65535) {
      return fail<ParsedUrl>(ErrorCode::invalid_argument, "invalid URL port");
    }
    parsed.port = std::to_string(number);
  }

  if (authority_end == std::string_view::npos) {
    parsed.target = "/";
  } else if (url[authority_end] == '?') {
    parsed.target = "/" + std::string(url.substr(authority_end));
  } else {
    parsed.target = std::string(url.substr(authority_end));
  }
  if (containsWhitespaceOrControl(parsed.target)) {
    return fail<ParsedUrl>(ErrorCode::invalid_argument,
                           "URL path contains whitespace or control characters");
  }
  return parsed;
}

}  // namespace liveness
