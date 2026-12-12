#pragma once

#include <cstdint>
#include <limits>
#include <optional>

#include <lobcore/types.hpp>

namespace lobcore {

struct KernelConfig {
  Timestamp end_time = std::numeric_limits<Timestamp>::max();
  // Lifetime budget across run/run_until continuations. nullopt = no limit.
  std::optional<std::uint64_t> max_events;
  std::uint64_t master_seed = 0;
};

}  // namespace lobcore
