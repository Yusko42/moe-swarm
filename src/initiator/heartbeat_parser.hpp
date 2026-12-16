#pragma once  // NOLINT(llvm-header-guard)

#include <nlohmann/json.hpp>
#include <string>
#include <tl/expected.hpp>
#include <utility>

#include "registry/states.hpp"

namespace swarm::initiator {

// Parsing error from a heartbeat body. `code` is a short machine-readable
// string used in the HTTP 400 response; the registry is never touched.
struct HeartbeatParseError {
    std::string code;
};

[[nodiscard]] tl::expected<ObservedState, HeartbeatParseError> parse_heartbeat(const nlohmann::json& body,
                                                                               const ObservedState& previous);

}  // namespace swarm::initiator