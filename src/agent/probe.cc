#include "agent/probe.h"

#include <chrono>
#include <exception>
#include <string>

#include "agent/ping_probe.h"
#include "common/http_client.h"
#include "common/model.h"

namespace liveness {

v1::ProbeResult Prober::probe(const v1::Group& group, const v1::Target& target,
                              std::uint64_t group_revision) const noexcept {
  return probe(target, group.name(), group_revision, group.timeout_ms());
}

v1::ProbeResult Prober::probe(const v1::Target& target, const std::string& group_name,
                              std::uint64_t group_revision,
                              std::uint32_t default_timeout_ms) const noexcept {
  using Clock = std::chrono::steady_clock;
  const auto started = Clock::now();
  v1::ProbeResult result;
  try {
    result.set_result_id(newUuid());
    result.set_group_name(group_name);
    result.set_group_revision(group_revision);
    result.set_target_id(target.id());
    result.set_up(false);

    const std::uint32_t timeout_ms = target.timeout_ms() != 0 ? target.timeout_ms() : default_timeout_ms;
    switch (target.type()) {
      case v1::HTTP:
      case v1::HTTPS: {
        HttpRequest request;
        request.url = target.url();
        request.method = "GET";
        request.timeout_ms = timeout_ms;
        request.verify_tls = target.verify_tls();
        // A liveness check needs only the status line and headers. Ask for a
        // single byte so a server that honours Range does not stream a whole
        // page at us: the body is discarded anyway, and on a 30s interval it
        // accounted for almost all of the agent's bandwidth.
        request.headers.emplace_back("Range", "bytes=0-0");
        request.max_response_body_bytes = 0;
        const auto response = performHttpRequest(request);
        if (!response) {
          result.set_error(response.error().message);
        } else {
          const int status = response->status_code;
          const auto minimum = static_cast<int>(target.expected_status_min());
          const auto maximum = static_cast<int>(target.expected_status_max());
          // 416 answers a Range request against a zero-length resource. The
          // service is plainly alive and speaking HTTP, so a liveness probe
          // must not report it DOWN merely because it had no bytes to send.
          const bool range_unsatisfiable = status == 416;
          result.set_up(range_unsatisfiable || (status >= minimum && status <= maximum));
          if (!result.up()) {
            result.set_error("unexpected HTTP status " + std::to_string(status) + " (expected " +
                             std::to_string(minimum) + "-" + std::to_string(maximum) + ")");
          }
        }
        break;
      }
      case v1::PING: {
        const PingResponse response = performPing(target.host(), timeout_ms);
        result.set_up(response.up);
        if (!response.error.empty()) result.set_error(response.error);
        break;
      }
      default:
        result.set_error("unsupported probe type " + std::to_string(static_cast<int>(target.type())));
        break;
    }
  } catch (const std::exception& e) {
    result.set_up(false);
    result.set_error(std::string("probe failed: ") + e.what());
  } catch (...) {
    result.set_up(false);
    result.set_error("probe failed with an unknown error");
  }
  result.set_duration_ms(std::chrono::duration<double, std::milli>(Clock::now() - started).count());
  result.set_observed_at_unix_ms(unixTimeMs());
  return result;
}

}  // namespace liveness
