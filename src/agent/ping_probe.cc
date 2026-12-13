#include "agent/ping_probe.h"

#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <netdb.h>
#include <netinet/ip.h>
#include <netinet/ip_icmp.h>
#include <netinet/icmp6.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <string>
#include <system_error>

namespace liveness {
namespace {

using Clock = std::chrono::steady_clock;

class FileDescriptor {
 public:
  explicit FileDescriptor(int fd = -1) noexcept : fd_(fd) {}
  ~FileDescriptor() {
    if (fd_ >= 0) (void)::close(fd_);
  }
  FileDescriptor(const FileDescriptor&) = delete;
  FileDescriptor& operator=(const FileDescriptor&) = delete;
  void reset(int fd = -1) noexcept {
    if (fd_ >= 0) (void)::close(fd_);
    fd_ = fd;
  }
  int get() const noexcept { return fd_; }
  explicit operator bool() const noexcept { return fd_ >= 0; }

 private:
  int fd_;
};

std::string errnoMessage(const std::string& prefix, int error) {
  return prefix + ": " + std::error_code(error, std::generic_category()).message();
}

struct PingAttempt {
  bool up{false};
  std::string error;
};

PingAttempt pingDestination(const sockaddr* destination, socklen_t destination_length,
                            int family, std::uint32_t timeout_ms,
                            Clock::time_point deadline) {
  PingAttempt attempt;
  const int protocol = family == AF_INET ? static_cast<int>(IPPROTO_ICMP)
                                           : static_cast<int>(IPPROTO_ICMPV6);

  int socket_error = 0;
  FileDescriptor socket(::socket(family, SOCK_DGRAM | SOCK_CLOEXEC, protocol));
  bool datagram = true;
  if (!socket) {
    socket_error = errno;
    datagram = false;
    socket.reset(::socket(family, SOCK_RAW | SOCK_CLOEXEC, protocol));
    if (!socket) {
      const int raw_error = errno;
      const std::string family_name = family == AF_INET ? "IPv4" : "IPv6";
      if (socket_error == EACCES || socket_error == EPERM ||
          raw_error == EACCES || raw_error == EPERM) {
        attempt.error = family_name + " ping requires ICMP datagram permission or CAP_NET_RAW: "
                        "datagram socket: " +
                        std::error_code(socket_error, std::generic_category()).message() +
                        "; raw socket: " +
                        std::error_code(raw_error, std::generic_category()).message();
      } else {
        attempt.error = "failed to open " + family_name + " ICMP sockets: datagram: " +
                        std::error_code(socket_error, std::generic_category()).message() +
                        "; raw: " +
                        std::error_code(raw_error, std::generic_category()).message();
      }
      return attempt;
    }
  }

  static std::atomic<std::uint16_t> sequence_counter{0};
  const std::uint16_t sequence = ++sequence_counter;
  const std::uint16_t identifier = static_cast<std::uint16_t>(::getpid() & 0xffff);
  std::array<std::uint8_t, 64> packet{};
  const std::size_t packet_size =
      buildEchoRequest(family, identifier, sequence, packet.data(), packet.size());
  if (packet_size == 0) {
    attempt.error = "unsupported address family for ping";
    return attempt;
  }

  const ssize_t sent = ::sendto(socket.get(), packet.data(), packet_size, 0,
                                destination, destination_length);
  if (sent < 0) {
    attempt.error = errnoMessage("ping sendto failed", errno);
    return attempt;
  }
  if (static_cast<std::size_t>(sent) != packet_size) {
    attempt.error = "ping sent an incomplete ICMP packet";
    return attempt;
  }

  for (;;) {
    const auto now = Clock::now();
    if (now >= deadline) {
      attempt.error = "ping timed out after " + std::to_string(timeout_ms) + " ms";
      return attempt;
    }
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
    const int wait_ms = static_cast<int>(std::max<std::int64_t>(1, std::min<std::int64_t>(
        remaining, std::numeric_limits<int>::max())));
    pollfd descriptor{};
    descriptor.fd = socket.get();
    descriptor.events = POLLIN;
    const int poll_result = ::poll(&descriptor, 1, wait_ms);
    if (poll_result == 0) {
      attempt.error = "ping timed out after " + std::to_string(timeout_ms) + " ms";
      return attempt;
    }
    if (poll_result < 0) {
      if (errno == EINTR) continue;
      attempt.error = errnoMessage("ping poll failed", errno);
      return attempt;
    }
    if ((descriptor.revents & (POLLERR | POLLNVAL)) != 0) {
      attempt.error = "ping socket reported an error";
      return attempt;
    }
    if ((descriptor.revents & POLLIN) == 0) continue;

    std::array<std::uint8_t, 2048> buffer{};
    sockaddr_storage source{};
    socklen_t source_size = sizeof(source);
    const ssize_t received = ::recvfrom(socket.get(), buffer.data(), buffer.size(), 0,
                                        reinterpret_cast<sockaddr*>(&source), &source_size);
    if (received < 0) {
      if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
      attempt.error = errnoMessage("ping recvfrom failed", errno);
      return attempt;
    }
    if (family == AF_INET) {
      if (source.ss_family != AF_INET) continue;
      const auto* from = reinterpret_cast<const sockaddr_in*>(&source);
      const auto* to = reinterpret_cast<const sockaddr_in*>(destination);
      if (from->sin_addr.s_addr != to->sin_addr.s_addr) continue;
    } else {
      if (source.ss_family != AF_INET6) continue;
      const auto* from = reinterpret_cast<const sockaddr_in6*>(&source);
      const auto* to = reinterpret_cast<const sockaddr_in6*>(destination);
      if (std::memcmp(&from->sin6_addr, &to->sin6_addr, sizeof(in6_addr)) != 0) continue;
    }

    std::size_t offset = 0;
    if (!datagram && family == AF_INET) {
      if (received < static_cast<ssize_t>(sizeof(iphdr))) continue;
      const auto* ip = reinterpret_cast<const iphdr*>(buffer.data());
      if (ip->version != 4 || ip->ihl < 5) continue;
      offset = static_cast<std::size_t>(ip->ihl) * 4U;
    } else if (!datagram && family == AF_INET6) {
      // Some Linux configurations prepend the IPv6 header to raw ICMPv6
      // replies, while others return only the ICMPv6 message.
      if (received >= 40 && (buffer[0] >> 4U) == 6U && buffer[6] == IPPROTO_ICMPV6) {
        offset = 40;
      }
    }

    if (family == AF_INET) {
      if (received < static_cast<ssize_t>(offset + sizeof(icmphdr))) continue;
      const auto* reply = reinterpret_cast<const icmphdr*>(buffer.data() + offset);
      if (reply->type != ICMP_ECHOREPLY || reply->code != 0) continue;
      if (ntohs(reply->un.echo.sequence) != sequence) continue;
      if (!datagram && ntohs(reply->un.echo.id) != identifier) continue;
    } else {
      if (received < static_cast<ssize_t>(offset + sizeof(icmp6_hdr))) continue;
      const auto* reply = reinterpret_cast<const icmp6_hdr*>(buffer.data() + offset);
      if (reply->icmp6_type != ICMP6_ECHO_REPLY || reply->icmp6_code != 0) continue;
      if (ntohs(reply->icmp6_seq) != sequence) continue;
      // Linux rewrites the identifier on unprivileged ICMP datagram sockets.
      if (!datagram && ntohs(reply->icmp6_id) != identifier) continue;
    }
    attempt.up = true;
    return attempt;
  }
}

}  // namespace

std::uint16_t icmpChecksum(const void* data, std::size_t size) noexcept {
  const auto* bytes = static_cast<const std::uint8_t*>(data);
  std::uint32_t sum = 0;
  while (size >= 2) {
    sum += static_cast<std::uint32_t>(bytes[0]) << 8U;
    sum += static_cast<std::uint32_t>(bytes[1]);
    bytes += 2;
    size -= 2;
  }
  if (size != 0) sum += static_cast<std::uint32_t>(bytes[0]) << 8U;
  while ((sum >> 16U) != 0) sum = (sum & 0xffffU) + (sum >> 16U);
  return static_cast<std::uint16_t>(~sum & 0xffffU);
}

std::size_t buildEchoRequest(int family, std::uint16_t identifier, std::uint16_t sequence,
                             std::uint8_t* buffer, std::size_t capacity) noexcept {
  if (buffer == nullptr) return 0;
  if (family == AF_INET) {
    struct EchoPacket {
      icmphdr header;
      std::array<std::uint8_t, 32> payload;
    } echo{};
    echo.header.type = ICMP_ECHO;
    echo.header.code = 0;
    echo.header.un.echo.id = htons(identifier);
    echo.header.un.echo.sequence = htons(sequence);
    for (std::size_t i = 0; i < echo.payload.size(); ++i) {
      echo.payload[i] = static_cast<std::uint8_t>(i);
    }
    // Linux leaves the ICMPv4 checksum to the sender on raw sockets. The
    // checksum is computed over the packet in network byte order and the
    // standard algorithm yields the value in host order, so it must be stored
    // big-endian: writing it verbatim byte-swaps it on little-endian hosts and
    // strict peers (notably AWS) drop the request without replying.
    echo.header.checksum = htons(icmpChecksum(&echo, sizeof(echo)));
    if (capacity < sizeof(echo)) return 0;
    std::memcpy(buffer, &echo, sizeof(echo));
    return sizeof(echo);
  }
  if (family == AF_INET6) {
    struct EchoPacketV6 {
      icmp6_hdr header;
      std::array<std::uint8_t, 32> payload;
    } echo{};
    echo.header.icmp6_type = ICMP6_ECHO_REQUEST;
    echo.header.icmp6_code = 0;
    echo.header.icmp6_id = htons(identifier);
    echo.header.icmp6_seq = htons(sequence);
    // Linux computes the ICMPv6 checksum for both raw and datagram ICMPv6
    // sockets. The checksum field must be zero in the user-supplied packet.
    echo.header.icmp6_cksum = 0;
    for (std::size_t i = 0; i < echo.payload.size(); ++i) {
      echo.payload[i] = static_cast<std::uint8_t>(i);
    }
    if (capacity < sizeof(echo)) return 0;
    std::memcpy(buffer, &echo, sizeof(echo));
    return sizeof(echo);
  }
  return 0;
}

PingResponse performPing(const std::string& host, std::uint32_t timeout_ms) noexcept {
  PingResponse response;
  const auto started = Clock::now();
  const auto deadline = started + std::chrono::milliseconds(timeout_ms);
  try {
    if (host.empty()) {
      response.error = "ping host is empty";
      response.duration_ms = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
      return response;
    }
    if (timeout_ms == 0) {
      response.error = "ping timeout_ms must be greater than zero";
      response.duration_ms = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
      return response;
    }

    std::string normalized_host = host;
    if (normalized_host.size() >= 2 && normalized_host.front() == '[' &&
        normalized_host.back() == ']') {
      normalized_host = normalized_host.substr(1, normalized_host.size() - 2);
    }

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    // ICMP is not a getaddrinfo socket service on glibc; resolve only the
    // address family and select the ICMP socket type after resolution.
    hints.ai_socktype = 0;
    hints.ai_protocol = 0;
    addrinfo* addresses = nullptr;
    const int resolve_result = ::getaddrinfo(normalized_host.c_str(), nullptr, &hints, &addresses);
    if (resolve_result != 0) {
      response.error = "ping DNS resolution failed: " + std::string(::gai_strerror(resolve_result));
      response.duration_ms = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
      return response;
    }
    std::unique_ptr<addrinfo, decltype(&::freeaddrinfo)> holder(addresses, &::freeaddrinfo);
    if (addresses == nullptr) {
      response.error = "ping DNS resolution returned no address";
      response.duration_ms = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
      return response;
    }

    std::string last_error = "ping DNS resolution returned no IPv4 or IPv6 address";
    bool attempted = false;
    for (const addrinfo* address = addresses; address != nullptr; address = address->ai_next) {
      if (address->ai_addr == nullptr ||
          (address->ai_family != AF_INET && address->ai_family != AF_INET6)) {
        continue;
      }
      attempted = true;
      if (Clock::now() >= deadline) {
        last_error = "ping timed out after " + std::to_string(timeout_ms) + " ms";
        break;
      }
      const auto attempt = pingDestination(address->ai_addr,
                                           static_cast<socklen_t>(address->ai_addrlen),
                                           address->ai_family, timeout_ms, deadline);
      if (attempt.up) {
        response.up = true;
        response.error.clear();
        break;
      }
      last_error = attempt.error;
    }
    if (!response.up) {
      response.error = attempted ? last_error
                                 : "ping DNS resolution returned no IPv4 or IPv6 address";
    }
  } catch (const std::exception& e) {
    response.up = false;
    response.error = std::string("ping failed: ") + e.what();
  } catch (...) {
    response.up = false;
    response.error = "ping failed with an unknown error";
  }
  response.duration_ms = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
  return response;
}

}  // namespace liveness
