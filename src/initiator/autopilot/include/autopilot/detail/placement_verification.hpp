#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "autopilot/autopilot.hpp"
#include "autopilot/detail/planner_bridge.hpp"

namespace swarm::initiator::autopilot::detail {

[[nodiscard]] inline bool belongs_to_deployment(const PlacementProbeResult& result,
                                                types::DeploymentId deployment_id) noexcept {
    return result.deployment_id == deployment_id;
}

// Structural/plan verification of a PlacementProbeResult. Returns a failure
// description (code is always PlacementMismatch) or nullopt when the observed
// nodes cover [0, total_layers) contiguously and exactly match planned ranges.
struct PlacementVerificationFailure {
    std::string node_id;
    std::string reason;
    std::optional<LayerRange> planned_range;
    std::optional<LayerRange> observed_range;
    std::optional<std::string> expected_output_node;
    std::optional<std::string> observed_output_node;
    std::optional<std::string> deployment_id_text;
};

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): failure fields are positional but strongly named.
[[nodiscard]] inline PlacementVerificationFailure make_placement_failure(
    std::string node_id, std::string reason, std::optional<LayerRange> planned_range = std::nullopt,
    std::optional<LayerRange> observed_range = std::nullopt) {
    return PlacementVerificationFailure{
        .node_id = std::move(node_id),
        .reason = std::move(reason),
        .planned_range = planned_range,
        .observed_range = observed_range,
        .expected_output_node = std::nullopt,
        .observed_output_node = std::nullopt,
        .deployment_id_text = std::nullopt,
    };
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): deployment id and layer total are distinct plan fields.
[[nodiscard]] inline std::optional<PlacementVerificationFailure> verify_placement_probe(
    const PlacementProbeResult& result, types::DeploymentId deployment_id, const std::vector<PlannedRange>& planned,
    std::uint16_t total_layers, std::optional<std::string> expected_output_node_id = std::nullopt) {
    if (!belongs_to_deployment(result, deployment_id)) {
        auto failure = make_placement_failure({}, "deployment_mismatch");
        failure.deployment_id_text = std::to_string(deployment_id);
        return failure;
    }
    if (result.nodes.empty()) {
        return make_placement_failure({}, "empty_nodes");
    }
    if (total_layers == 0) {
        return make_placement_failure({}, "invalid_total_layers");
    }

    std::set<std::string> planned_ids;
    for (const auto& item : planned) {
        planned_ids.insert(item.node_id);
    }

    std::set<std::string> seen_ids;
    std::vector<ObservedLayers> observed;
    observed.reserve(result.nodes.size());
    for (const auto& node : result.nodes) {
        if (!seen_ids.insert(node.node_id).second) {
            return make_placement_failure(node.node_id, "duplicate_node");
        }
        if (!planned_ids.contains(node.node_id)) {
            return make_placement_failure(node.node_id, "unexpected_node");
        }
        if (node.range.empty()) {
            return make_placement_failure(node.node_id, "empty_range");
        }
        if (node.range.first >= total_layers || node.range.end > total_layers) {
            return make_placement_failure(node.node_id, "range_out_of_bounds");
        }
        observed.push_back(node);
    }

    for (const auto& item : planned) {
        if (!seen_ids.contains(item.node_id)) {
            return make_placement_failure(item.node_id, "missing_node");
        }
    }
    if (seen_ids.size() != planned_ids.size()) {
        return make_placement_failure({}, "node_count_mismatch");
    }

    std::ranges::sort(observed, [](const ObservedLayers& lhs, const ObservedLayers& rhs) {
        return lhs.range.first < rhs.range.first;
    });
    std::uint32_t cursor = 0;
    for (const auto& node : observed) {
        if (node.range.first < cursor) {
            return make_placement_failure(node.node_id, "overlapping_ranges");
        }
        if (node.range.first != cursor) {
            return make_placement_failure(node.node_id, "non_contiguous_coverage");
        }
        cursor = node.range.end;
    }
    if (cursor != total_layers) {
        return make_placement_failure({}, "incomplete_coverage");
    }

    for (const auto& item : planned) {
        const auto actual = std::ranges::find_if(
            observed, [&item](const ObservedLayers& node) { return node.node_id == item.node_id; });
        if (actual == observed.end()) {
            return make_placement_failure(item.node_id, "missing_node");
        }
        if (actual->range != item.range) {
            return make_placement_failure(item.node_id, "range_mismatch", item.range, actual->range);
        }
    }

    if (expected_output_node_id.has_value()) {
        const bool output_matches =
            result.output_node_id.has_value() && *result.output_node_id == *expected_output_node_id;
        if (!output_matches) {
            auto failure =
                make_placement_failure(result.output_node_id.value_or(std::string{}), "output_node_mismatch");
            failure.expected_output_node = *expected_output_node_id;
            failure.observed_output_node = result.output_node_id;
            return failure;
        }
    }
    return std::nullopt;
}

}  // namespace swarm::initiator::autopilot::detail
