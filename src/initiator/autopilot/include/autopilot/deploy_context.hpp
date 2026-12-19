#pragma once

#include <chrono>
#include <cstdint>
#include <optional>

#include "planner/planner.hpp"
#include "types/types.hpp"

namespace swarm::initiator::autopilot {

// Snapshot of a single deployment attempt. A new context is built on every
// /start or rebuild trigger; deployment_id comes from the monotonically
// increasing counter owned by Autopilot.
struct DeployContext {
    types::DeploymentId deployment_id = 0;
    types::DeployPhase phase = types::DeployPhase::Baseline;
    std::chrono::steady_clock::time_point phase_started_at{};
    std::chrono::milliseconds phase_timeout{0};
    std::optional<planner::Placement> placement;
    std::uint64_t timer_id = 0;
    bool baseline_done = false;
    // Measured by the verify probe; nullopt until the probe has completed.
    std::optional<double> actual_tok_s;
};

}  // namespace swarm::initiator::autopilot