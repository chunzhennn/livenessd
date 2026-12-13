#pragma once

#include <cstdint>
#include <string>

#include "liveness.pb.h"

namespace liveness {

class Prober {
 public:
  v1::ProbeResult probe(const v1::Group& group, const v1::Target& target,
                        std::uint64_t group_revision) const noexcept;

  v1::ProbeResult probe(const v1::Target& target, const std::string& group_name,
                        std::uint64_t group_revision, std::uint32_t default_timeout_ms) const noexcept;
};

}  // namespace liveness
