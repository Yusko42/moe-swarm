#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "engine/launch_config.hpp"
#include "planner/planner.hpp"
#include "registry/node_registry.hpp"
#include "types/types.hpp"

namespace swarm::initiator::autopilot::detail {

// Temporary bridge between the registry's string node ids ("n1", "n2", ...)
// and the binary types::NodeId the planner speaks. The bijection is local to
// one planning round and is kept next to the NodeSet so placement shares can
// be mapped back to registry records.
// TODO: unify identifier types across registry / planner / autopilot.
class NodeIdMap {
   public:
    // Idempotent: the same registry id always yields the same NodeId.
    [[nodiscard]] types::NodeId assign(const std::string& node_id);
    [[nodiscard]] std::optional<std::string> resolve(const types::NodeId& id) const;
    [[nodiscard]] std::size_t size() const noexcept { return entries_.size(); }

   private:
    std::vector<std::pair<types::NodeId, std::string>> entries_;
};

struct PlannerInput {
    planner::NodeSet nodes;
    NodeIdMap ids;
    std::string initiator_node_id;
};

// Builds the planner input from a registry snapshot. Only the initiator and
// neighbours that may hold layers (Idle / Assigned) are passed on; the planner
// applies its own eligibility rules on top.
[[nodiscard]] PlannerInput build_planner_input(const std::vector<NodeRecord>& records);

[[nodiscard]] bool has_complete_rpc_topology(const planner::Placement& placement,
                                             const engine::LaunchConfig& config) noexcept;

// Converts a placement into engine launch flags (§14.1).
[[nodiscard]] engine::LaunchConfig build_launch_config(const std::filesystem::path& model_path, std::uint16_t port,
                                                       const planner::Placement& placement, const NodeIdMap& ids,
                                                       const std::vector<NodeRecord>& records,
                                                       types::DeploymentId deployment_id);

struct PlannedRange {
    std::string node_id;
    LayerRange range;
};

// Planned block ranges: the initiator owns the prefix, RPC devices split the
// suffix in device order (§4.6). The output layer placement is returned
// separately by planned_output_node_id().
[[nodiscard]] std::vector<PlannedRange> planned_ranges(const planner::Placement& placement, const NodeIdMap& ids,
                                                       const std::string& initiator_node_id);

[[nodiscard]] std::optional<std::string> planned_output_node_id(const planner::Placement& placement,
                                                                const NodeIdMap& ids,
                                                                const std::string& initiator_node_id);

[[nodiscard]] std::string format_placement_summary(const planner::Placement& placement, const NodeIdMap& ids,
                                                   const std::string& initiator_node_id,
                                                   const std::vector<NodeRecord>& records);

}  // namespace swarm::initiator::autopilot::detail
