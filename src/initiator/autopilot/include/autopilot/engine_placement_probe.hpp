#pragma once  // NOLINT(llvm-header-guard)

#include <optional>

#include "autopilot/autopilot.hpp"
#include "engine/engine.hpp"
#include "registry/node_registry.hpp"

namespace swarm::initiator::autopilot {

// Adapter from engine placement diagnostics to Autopilot::PlacementProbe.
// Maps observed RPC device endpoints to internal NodeRegistry ids (CPU maps to
// the initiator), converts layer assignments into one contiguous LayerRange per
// node, and fails closed on missing/inconsistent/ambiguous data.
class EnginePlacementProbe {
   public:
    EnginePlacementProbe(const engine::Engine& engine, const NodeRegistry& registry) noexcept
        : engine_(engine), registry_(registry) {}

    [[nodiscard]] std::optional<PlacementProbeResult> probe() const;
    [[nodiscard]] PlacementProbeStatus probe_status() const;
    [[nodiscard]] std::string failure_reason() const;

    // Pure mapping helper (also used by unit tests). When
    // current_deployment_id is set, observation.deployment_id must match it.
    [[nodiscard]] static std::optional<PlacementProbeResult> from_observation(
        const engine::EnginePlacementObservation& observation, const NodeRegistry& registry,
        std::optional<types::DeploymentId> current_deployment_id = std::nullopt);

   private:
    const engine::Engine& engine_;
    const NodeRegistry& registry_;
};

}  // namespace swarm::initiator::autopilot
