#include <string>

#include "common/http_client.h"
#include "common/url.h"
#include "test_support.h"

namespace {

void parsesIpv4Url() {
  const auto parsed = liveness::parseHttpUrl("http://127.0.0.1:8080/health?full=1");
  CHECK_TRUE(parsed.has_value());
  CHECK_EQ(parsed->host, "127.0.0.1");
  CHECK_EQ(parsed->port, "8080");
  CHECK_EQ(parsed->target, "/health?full=1");
  CHECK_TRUE(!parsed->tls);
  CHECK_TRUE(!parsed->ipv6);
}

void parsesBracketedIpv6Url() {
  const auto parsed = liveness::parseHttpUrl("https://[::1]:8443/health");
  CHECK_TRUE(parsed.has_value());
  CHECK_EQ(parsed->host, "::1");
  CHECK_EQ(parsed->port, "8443");
  CHECK_TRUE(parsed->tls);
  CHECK_TRUE(parsed->ipv6);
}

void parsesIpv6WithDefaultPort() {
  const auto parsed = liveness::parseHttpUrl("http://[2001:db8::1]/");
  CHECK_TRUE(parsed.has_value());
  CHECK_EQ(parsed->host, "2001:db8::1");
  CHECK_EQ(parsed->port, "80");
  CHECK_EQ(parsed->target, "/");
}

void rejectsInvalidUrls() {
  const auto cases = {
      "not-a-url",
      "ftp://example.com/file",
      "http://user:pass@example.com/",
      "http://example.com/#fragment",
      "http://[::1/",
      "http://[not-an-address]/",
      "http://2001:db8::1/",
      "http://example.com:0/",
      "http://example.com:65536/",
      "http://example.com/a b",
  };
  for (const auto* value : cases) {
    CHECK_TRUE(!liveness::parseHttpUrl(value).has_value());
  }
}

void rejectsUnsafeRequestHeaders() {
  liveness::HttpRequest request;
  request.url = "http://127.0.0.1/";
  request.headers = {{"Host", "attacker.example"}};
  const auto response = liveness::performHttpRequest(request);
  CHECK_TRUE(!response.has_value());
  CHECK_EQ(response.error().code, liveness::ErrorCode::invalid_argument);

  request.headers = {{"Content-Length", "999"}};
  const auto response2 = liveness::performHttpRequest(request);
  CHECK_TRUE(!response2.has_value());
  CHECK_EQ(response2.error().code, liveness::ErrorCode::invalid_argument);
}

}  // namespace

int main() {
  return test::run({
      {"parse IPv4 URL", parsesIpv4Url},
      {"parse bracketed IPv6 URL", parsesBracketedIpv6Url},
      {"parse IPv6 URL with default port", parsesIpv6WithDefaultPort},
      {"reject invalid URLs", rejectsInvalidUrls},
      {"reject unsafe request headers", rejectsUnsafeRequestHeaders},
  });
}
