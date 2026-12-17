#pragma once

#include <chrono>
#include <cstdint>
#include <optional>

#include "planner/planner.hpp"
#include "types/types.hpp"

namespace swarm::initiator::autopilot {

// Snapshot of a single deployment attempt.
// A new DeployContext is constructed on every /start or rebuild trigger;
// the deployment_id is taken from the monotonically increasing counter
// owned by Autopilot. Old contexts are discarded on transition to Idle.
struct DeployContext {
    types::DeploymentId deployment_id = 0;
    types::DeployPhase phase = types::DeployPhase::Baseline;
    std::chrono::steady_clock::time_point phase_started_at{};
    std::optional<planner::Placement> placement;
    std::uint64_t timer_id = 0;  // TimerService id for the current phase deadline
    bool baseline_done = false;  // S1 is one-shot per swarm lifetime (§5.1)
};

}  // namespace swarm::initiator::autopilot