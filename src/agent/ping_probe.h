#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace liveness {

struct PingResponse {
  bool up{false};
  double duration_ms{0.0};
  std::string error;
};

// Standard Internet checksum, exposed for deterministic unit testing.
// The returned value is the checksum in host order; serialize it with htons()
// when writing it into a packet.
std::uint16_t icmpChecksum(const void* data, std::size_t size) noexcept;

// Builds one ICMP (AF_INET) or ICMPv6 (AF_INET6) echo request into buffer and
// returns its length, or 0 when the family is unsupported.
//
// Exposed so tests can verify the wire format. The checksum in particular must
// be stored in network byte order: Linux requires the sender to compute the
// ICMPv4 checksum on raw sockets and does not fix it up, so a byte-swapped
// value produces packets that hosts such as AWS silently drop.
std::size_t buildEchoRequest(int family, std::uint16_t identifier, std::uint16_t sequence,
                             std::uint8_t* buffer, std::size_t capacity) noexcept;

// Resolves host to IPv4 or IPv6 and sends one ICMP/ICMPv6 echo request. Linux only.
// IPv6 literals may be passed either as 2001:db8::1 or [2001:db8::1].
PingResponse performPing(const std::string& host, std::uint32_t timeout_ms) noexcept;

}  // namespace liveness
