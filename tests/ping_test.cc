#include <array>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <utility>

#include <netinet/icmp6.h>
#include <netinet/ip_icmp.h>
#include <sys/socket.h>

#include "agent/ping_probe.h"
#include "test_support.h"

namespace {

void knownChecksumVector() {
  const std::array<std::uint8_t, 16> packet{
      0x08, 0x00, 0x00, 0x00, 0x12, 0x34, 0x01, 0x02,
      'l', 'i', 'v', 'e', 'n', 'e', 's', 's',
  };
  CHECK_EQ(liveness::icmpChecksum(packet.data(), packet.size()), 0x2022U);
}

void checksumCoversPacket() {
  std::array<std::uint8_t, 16> packet{
      0x08, 0x00, 0x00, 0x00, 0x12, 0x34, 0x01, 0x02,
      'l', 'i', 'v', 'e', 'n', 'e', 's', 's',
  };
  const auto checksum = liveness::icmpChecksum(packet.data(), packet.size());
  packet[2] = static_cast<std::uint8_t>(checksum >> 8);
  packet[3] = static_cast<std::uint8_t>(checksum & 0xffU);
  CHECK_EQ(liveness::icmpChecksum(packet.data(), packet.size()), 0U);
}

void localhostIpv4PingWhenPermitted() {
  const auto result = liveness::performPing("127.0.0.1", 200);
  if (std::getenv("LIVENESS_REQUIRE_PING") != nullptr) {
    if (!result.up) std::cerr << "localhost IPv4 ping error: " << result.error << '\n';
    CHECK_TRUE(result.up);
  } else {
    CHECK_TRUE(result.up || !result.error.empty());
  }
}

void localhostIpv6PingWhenPermitted() {
  for (const auto* host : {"::1", "[::1]"}) {
    const auto result = liveness::performPing(host, 200);
    if (std::getenv("LIVENESS_REQUIRE_PING") != nullptr) {
      if (!result.up) std::cerr << "localhost IPv6 ping error (" << host << "): "
                                << result.error << '\n';
      CHECK_TRUE(result.up);
    } else {
      CHECK_TRUE(result.up || !result.error.empty());
    }
  }
}

// The wire format is what actually breaks in production, so verify the bytes
// rather than only the helper's return value. Loopback hosts accept a bad
// ICMPv4 checksum, which is why a byte-swapped checksum passed every local
// test while AWS silently dropped the requests.
void echoRequestHasValidWireChecksum() {
  std::array<std::uint8_t, 64> packet{};
  const auto size = liveness::buildEchoRequest(AF_INET, 0x1234, 0x0001, packet.data(),
                                               packet.size());
  CHECK_EQ(size, 40U);

  const auto* header = reinterpret_cast<const icmphdr*>(packet.data());
  CHECK_EQ(static_cast<int>(header->type), static_cast<int>(ICMP_ECHO));
  CHECK_EQ(static_cast<int>(header->code), 0);
  // Identifier and sequence are stored big-endian.
  CHECK_EQ(packet[4], 0x12U);
  CHECK_EQ(packet[5], 0x34U);
  CHECK_EQ(packet[6], 0x00U);
  CHECK_EQ(packet[7], 0x01U);

  // A correct checksum makes the receiver's verification sum zero. Summing the
  // bytes as transmitted (network order) is exactly what a peer does.
  std::array<std::uint8_t, 64> copy = packet;
  copy[2] = 0;
  copy[3] = 0;
  const auto expected = liveness::icmpChecksum(copy.data(), size);
  CHECK_EQ(packet[2], static_cast<std::uint8_t>(expected >> 8));
  CHECK_EQ(packet[3], static_cast<std::uint8_t>(expected & 0xffU));

  // Byte 3 of a 40-byte packet must be non-zero for this id/sequence pair, so a
  // byte-swapped store is detectable: it would put the low byte in packet[2].
  CHECK_TRUE(packet[2] != 0 || packet[3] != 0);
  std::swap(copy[2], copy[3]);
  CHECK_TRUE(liveness::icmpChecksum(copy.data(), size) != 0U);
}

void echoRequestV6LeavesChecksumToKernel() {
  std::array<std::uint8_t, 64> packet{};
  const auto size = liveness::buildEchoRequest(AF_INET6, 0x1234, 0x0001, packet.data(),
                                               packet.size());
  CHECK_EQ(size, 40U);
  CHECK_EQ(static_cast<int>(packet[0]), static_cast<int>(ICMP6_ECHO_REQUEST));
  CHECK_EQ(static_cast<int>(packet[1]), 0);
  CHECK_EQ(packet[4], 0x12U);
  CHECK_EQ(packet[5], 0x34U);
  // Linux computes the ICMPv6 checksum itself; a non-zero value here would be
  // overwritten, but it must not be mistaken for a valid checksum.
  CHECK_EQ(static_cast<int>(packet[2]), 0);
  CHECK_EQ(static_cast<int>(packet[3]), 0);
}

void echoRequestRejectsUnsupportedFamily() {
  std::array<std::uint8_t, 64> packet{};
  CHECK_EQ(liveness::buildEchoRequest(AF_UNIX, 1, 1, packet.data(), packet.size()), 0U);
  CHECK_EQ(liveness::buildEchoRequest(AF_INET, 1, 1, packet.data(), 4), 0U);
}

}  // namespace

int main() {
  return test::run({
      {"ICMP known checksum vector", knownChecksumVector},
      {"ICMP checksum covers packet", checksumCoversPacket},
      {"ICMP echo request has valid wire checksum", echoRequestHasValidWireChecksum},
      {"ICMPv6 echo request leaves checksum to kernel", echoRequestV6LeavesChecksumToKernel},
      {"ICMP echo request rejects unsupported family", echoRequestRejectsUnsupportedFamily},
      {"localhost IPv4 ping when permitted", localhostIpv4PingWhenPermitted},
      {"localhost IPv6 ping when permitted", localhostIpv6PingWhenPermitted},
  });
}
