#include "common/crypto.h"

#include <array>
#include <iomanip>
#include <sstream>
#include <stdexcept>

#include <openssl/hmac.h>

namespace liveness {

std::string hmacSha256Hex(const std::string& secret, const std::string& body) {
  std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
  unsigned int length = 0;
  const auto* result = HMAC(EVP_sha256(), secret.data(), static_cast<int>(secret.size()),
                            reinterpret_cast<const unsigned char*>(body.data()), body.size(),
                            digest.data(), &length);
  if (result == nullptr) throw std::runtime_error("cannot calculate webhook HMAC");
  std::ostringstream output;
  output << std::hex << std::setfill('0');
  for (unsigned int i = 0; i < length; ++i) {
    output << std::setw(2) << static_cast<unsigned>(digest[i]);
  }
  return output.str();
}

}  // namespace liveness
