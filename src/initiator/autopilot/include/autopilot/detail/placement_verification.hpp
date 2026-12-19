#pragma once

#include "autopilot/autopilot.hpp"

namespace swarm::initiator::autopilot::detail {

[[nodiscard]] inline bool belongs_to_deployment(const PlacementProbeResult& result,
                                                types::DeploymentId deployment_id) noexcept {
    return result.deployment_id == deployment_id;
}

}  // namespace swarm::initiator::autopilot::detail
