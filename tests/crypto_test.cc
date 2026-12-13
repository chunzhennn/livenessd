#include "common/crypto.h"
#include "test_support.h"

namespace {
void rfc4231Vector() {
  const auto digest = liveness::hmacSha256Hex("key", "The quick brown fox jumps over the lazy dog");
  CHECK_EQ(digest, "f7bc83f430538424b13298e6aa6fb143ef4d59a14946175997479dbc2d1a3cd8");
}
}

int main() {
  return test::run({{"HMAC-SHA256 known vector", rfc4231Vector}});
}
