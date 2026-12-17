#pragma once  // NOLINT(llvm-header-guard)

#include <nlohmann/json.hpp>

#include "http/backend.hpp"

namespace swarm::initiator::http {

[[nodiscard]] nlohmann::json to_json(const StateSnapshot& snapshot);

}  // namespace swarm::initiator::http
