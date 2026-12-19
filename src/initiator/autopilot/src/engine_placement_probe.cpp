#include "autopilot/engine_placement_probe.hpp"

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace swarm::initiator::autopilot {
namespace {

constexpr std::uint16_t kDefaultRpcPort = 50052;

[[nodiscard]] std::string endpoint_for(const NodeRecord& record) {
    const auto port = record.observed.rpc_port != 0 ? record.observed.rpc_port : kDefaultRpcPort;
    return record.rpc_host + ":" + std::to_string(port);
}

[[nodiscard]] std::optional<std::map<std::uint16_t, std::string>> collect_layer_map(
    const engine::EnginePlacementObservation& observation) {
    std::map<std::uint16_t, std::string> layers = observation.layer_to_device;
    if (!layers.empty()) {
        return layers;
    }
    if (observation.layers.empty() || observation.layers.size() != observation.layer_devices.size()) {
        return std::nullopt;
    }
    for (std::size_t index = 0; index < observation.layers.size(); ++index) {
        if (observation.layer_devices[index].empty()) {
            return std::nullopt;
        }
        const auto [it, inserted] = layers.emplace(observation.layers[index], observation.layer_devices[index]);
        if (!inserted && it->second != observation.layer_devices[index]) {
            return std::nullopt;
        }
    }
    return layers;
}

}  // namespace

std::optional<PlacementProbeResult> EnginePlacementProbe::from_observation(
    const engine::EnginePlacementObservation& observation, const NodeRegistry& registry,
    std::optional<types::DeploymentId> current_deployment_id) {
    if (current_deployment_id.has_value() && observation.deployment_id != *current_deployment_id) {
        return std::nullopt;
    }
    if (observation.deployment_id == 0 || !observation.complete || observation.parse_error ||
        observation.expected_layers == 0) {
        return std::nullopt;
    }

    const auto records = registry.snapshot();
    std::vector<const NodeRecord*> initiators;
    std::map<std::string, std::vector<std::string>> endpoint_nodes;
    for (const auto& record : records) {
        if (record.role == NodeRole::Initiator) {
            initiators.push_back(&record);
            continue;
        }
        if (record.role != NodeRole::Neighbor || record.state == types::NodeState::Left ||
            record.state == types::NodeState::Lost || record.rpc_host.empty()) {
            continue;
        }
        endpoint_nodes[endpoint_for(record)].push_back(record.node_id);
    }
    if (initiators.size() != 1U) {
        return std::nullopt;
    }
    const std::string& initiator_id = initiators.front()->node_id;

    // Validate every device that declared an endpoint in the log.
    std::map<std::string, std::string> device_nodes;
    for (const auto& [device, endpoint] : observation.device_endpoints) {
        if (device == "CPU") {
            device_nodes.emplace(device, initiator_id);
            continue;
        }
        const auto it = endpoint_nodes.find(endpoint);
        if (it == endpoint_nodes.end() || it->second.size() != 1U) {
            return std::nullopt;
        }
        device_nodes.emplace(device, it->second.front());
    }

    const auto resolve_device_node = [&](std::string_view device) -> std::optional<std::string> {
        if (device == "CPU") {
            return initiator_id;
        }
        if (const auto it = device_nodes.find(std::string{device}); it != device_nodes.end()) {
            return it->second;
        }
        const auto endpoint_it = observation.device_endpoints.find(std::string{device});
        if (endpoint_it == observation.device_endpoints.end() || endpoint_it->second.empty()) {
            return std::nullopt;
        }
        const auto node_it = endpoint_nodes.find(endpoint_it->second);
        if (node_it == endpoint_nodes.end() || node_it->second.size() != 1U) {
            return std::nullopt;
        }
        return node_it->second.front();
    };

    auto layer_map = collect_layer_map(observation);
    if (!layer_map.has_value() || layer_map->empty()) {
        return std::nullopt;
    }
    const std::uint32_t total_layers = observation.expected_layers;
    if (total_layers == 0) {
        return std::nullopt;
    }

    std::vector<std::string> layer_node(total_layers);
    std::vector<bool> assigned(total_layers, false);
    for (const auto& [layer, device] : *layer_map) {
        if (device.empty() || layer >= total_layers || assigned[layer]) {
            return std::nullopt;
        }
        auto node_id = resolve_device_node(device);
        if (!node_id.has_value()) {
            return std::nullopt;
        }
        assigned[layer] = true;
        layer_node[layer] = std::move(*node_id);
    }
    for (const bool present : assigned) {
        if (!present) {
            return std::nullopt;
        }
    }

    if (!observation.output_layer_device.has_value() || observation.output_layer_device->empty()) {
        return std::nullopt;
    }
    auto output_node = resolve_device_node(*observation.output_layer_device);
    if (!output_node.has_value()) {
        return std::nullopt;
    }

    // Group layers by node while enforcing one contiguous range per node.
    std::vector<ObservedLayers> nodes;
    std::map<std::string, std::size_t> node_index;
    for (std::uint32_t layer = 0; layer < total_layers; ++layer) {
        const auto& node_id = layer_node[layer];
        if (const auto it = node_index.find(node_id); it == node_index.end()) {
            node_index.emplace(node_id, nodes.size());
            nodes.push_back(ObservedLayers{.node_id = node_id, .range = LayerRange{.first = layer, .end = layer + 1U}});
            continue;
        }
        auto& range = nodes[node_index.at(node_id)].range;
        if (range.end != layer) {
            return std::nullopt;  // Non-contiguous layers for one node.
        }
        range.end = layer + 1U;
    }

    // Defensive structural check: ranges must partition [0, total_layers)
    // without overlaps or gaps (grouping above guarantees this, but keep the
    // invariant explicit for future modifications).
    std::uint32_t cursor = 0;
    for (const auto& node : nodes) {
        if (node.range.first != cursor || node.range.empty() || node.range.end > total_layers) {
            return std::nullopt;
        }
        cursor = node.range.end;
    }
    if (cursor != total_layers) {
        return std::nullopt;
    }

    return PlacementProbeResult{.deployment_id = observation.deployment_id,
                                .nodes = std::move(nodes),
                                .output_node_id = std::move(output_node)};
}

PlacementProbeStatus EnginePlacementProbe::probe_status() const {
    const auto observation = engine_.placement_observation();
    if (!observation.has_value()) {
        return engine_.placement_diagnostics_state() == engine::PlacementDiagnosticsState::Pending
                   ? PlacementProbeStatus::Pending
                   : PlacementProbeStatus::Failed;
    }
    if (observation->parse_error) {
        return PlacementProbeStatus::Failed;
    }
    if (!observation->complete) {
        return PlacementProbeStatus::Pending;
    }
    if (observation->deployment_id == 0) {
        return PlacementProbeStatus::Failed;
    }
    const auto status = engine_.status();
    if (status.deployment_id != observation->deployment_id) {
        return PlacementProbeStatus::Failed;
    }
    return from_observation(*observation, registry_, status.deployment_id).has_value() ? PlacementProbeStatus::Ready
                                                                                       : PlacementProbeStatus::Failed;
}

std::string EnginePlacementProbe::failure_reason() const {
    const auto observation = engine_.placement_observation();
    if (observation.has_value()) {
        if (observation->parse_error) {
            return "placement_parse_error";
        }
        if (!observation->complete) {
            return "placement_diagnostics_pending";
        }
        if (observation->deployment_id == 0) {
            return "placement_deployment_id_missing";
        }
        const auto status = engine_.status();
        if (status.deployment_id != observation->deployment_id) {
            return "placement_deployment_id_mismatch";
        }
        if (!from_observation(*observation, registry_, status.deployment_id).has_value()) {
            return "placement_mapping_failed";
        }
        return {};
    }
    return engine_.placement_failure_reason().value_or("placement_diagnostics_unavailable");
}

std::optional<PlacementProbeResult> EnginePlacementProbe::probe() const {
    if (probe_status() != PlacementProbeStatus::Ready) {
        return std::nullopt;
    }
    const auto observation = engine_.placement_observation();
    if (!observation.has_value()) {
        return std::nullopt;
    }
    return from_observation(*observation, registry_, engine_.status().deployment_id);
}

}  // namespace swarm::initiator::autopilot
