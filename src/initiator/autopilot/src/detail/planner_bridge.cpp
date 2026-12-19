#include "autopilot/detail/planner_bridge.hpp"

#include <algorithm>
#include <cstddef>
#include <iomanip>
#include <sstream>
#include <string>

namespace swarm::initiator::autopilot::detail {

namespace {

// Architecture §6.6: the compute plane listens on 50052. Used when a node has
// not reported its RPC port yet.
constexpr std::uint16_t kDefaultRpcPort = 50052;

}  // namespace

types::NodeId NodeIdMap::assign(const std::string& node_id) {
    for (const auto& entry : entries_) {
        if (entry.second == node_id) {
            return entry.first;
        }
    }
    // Internal token, not a wire UUID: the ordinal is encoded in the low bytes.
    types::NodeId id{};
    const auto ordinal = static_cast<std::uint64_t>(entries_.size() + 1U);
    for (std::size_t i = 0; i < 8U; ++i) {
        id.at(15U - i) = static_cast<std::uint8_t>((ordinal >> (8U * i)) & 0xFFU);
    }
    entries_.emplace_back(id, node_id);
    return id;
}

std::optional<std::string> NodeIdMap::resolve(const types::NodeId& id) const {
    for (const auto& entry : entries_) {
        if (entry.first == id) {
            return entry.second;
        }
    }
    return std::nullopt;
}

PlannerInput build_planner_input(const std::vector<NodeRecord>& records) {
    PlannerInput input;
    for (const auto& record : records) {
        if (record.role == NodeRole::Initiator) {
            if (input.initiator_node_id.empty()) {
                input.initiator_node_id = record.node_id;
                input.nodes.initiator_memory_limit_bytes = record.memory_limit_bytes;
                input.nodes.initiator_mem_bw_Bps = record.caps.memory_bandwidth_bps;
            }
            continue;
        }
        if (!planner::eligible_for_layers(record.state)) {
            continue;
        }
        planner::RpcNode node;
        node.node_id = input.ids.assign(record.node_id);
        const auto& sample = record.observed.measurements;
        node.memory_limit_bytes = sample.available_bytes ? std::min(record.memory_limit_bytes, sample.available_bytes)
                                                         : record.memory_limit_bytes;
        node.cpu_score = sample.cpu_score;
        node.state = record.state;
        node.bandwidth_Bps = record.observed.measurements.bandwidth_bps;
        node.rtt_us = record.observed.measurements.rtt_us;
        node.cpu_cores = static_cast<std::uint32_t>(record.caps.cores);
        node.mem_bw_Bps = sample.mem_bw_Bps ? sample.mem_bw_Bps : record.caps.memory_bandwidth_bps;
        input.nodes.rpc.push_back(node);
    }
    return input;
}

bool has_complete_rpc_topology(const planner::Placement& placement, const engine::LaunchConfig& config) noexcept {
    return config.rpc_endpoints.size() == placement.rpc.size() && config.tensor_split.size() == placement.rpc.size();
}

engine::LaunchConfig build_launch_config(const std::filesystem::path& model_path, std::uint16_t port,
                                         const planner::Placement& placement, const NodeIdMap& ids,
                                         const std::vector<NodeRecord>& records, types::DeploymentId deployment_id) {
    engine::LaunchConfig config;
    config.model_path = model_path;
    config.port = port;
    config.deployment_id = deployment_id;
    config.n_gpu_layers = placement.n_gpu_layers;
    config.main_gpu = placement.main_gpu;
    // Actual placement is verified from llama-server debug diagnostics (-lv 5).
    config.placement_diagnostics = true;
    config.expected_layers = placement.n_layers_total;

    // Endpoint order must match tensor_split order (§14.1).
    for (const auto& share : placement.rpc) {
        const auto node_id = ids.resolve(share.node_id);
        if (!node_id.has_value()) {
            continue;
        }
        const auto it =
            std::ranges::find_if(records, [&](const NodeRecord& record) { return record.node_id == *node_id; });
        if (it == records.end()) {
            continue;
        }
        const auto rpc_port = it->observed.rpc_port != 0 ? it->observed.rpc_port : kDefaultRpcPort;
        config.rpc_endpoints.push_back(it->rpc_host + ":" + std::to_string(rpc_port));
    }

    config.tensor_split.reserve(placement.tensor_split.size());
    for (const auto value : placement.tensor_split) {
        config.tensor_split.push_back(static_cast<std::uint16_t>(value));
    }
    return config;
}

std::vector<PlannedRange> planned_ranges(const planner::Placement& placement, const NodeIdMap& ids,
                                         const std::string& initiator_node_id) {
    std::vector<PlannedRange> result;
    if (!initiator_node_id.empty() && placement.cpu_layers > 0) {
        result.push_back({initiator_node_id, LayerRange{0U, placement.cpu_layers}});
    }
    std::uint32_t cursor = placement.cpu_layers;
    for (const auto& share : placement.rpc) {
        const auto node_id = ids.resolve(share.node_id);
        if (!node_id.has_value()) {
            continue;
        }
        const auto end = cursor + share.layers;
        result.push_back({*node_id, LayerRange{cursor, end}});
        cursor = end;
    }
    return result;
}

std::optional<std::string> planned_output_node_id(const planner::Placement& placement, const NodeIdMap& ids,
                                                  const std::string& initiator_node_id) {
    if (!placement.rpc.empty()) {
        if (placement.output_node_id.has_value()) {
            return ids.resolve(*placement.output_node_id);
        }
        return ids.resolve(placement.rpc.back().node_id);
    }
    if (initiator_node_id.empty()) {
        return std::nullopt;
    }
    return initiator_node_id;
}

std::string format_placement_summary(const planner::Placement& placement, const NodeIdMap& ids,
                                     const std::string& initiator_node_id, const std::vector<NodeRecord>& records) {
    std::ostringstream output;
    output << "План размещения:\nУзел | Слои\n";

    for (const auto& range : planned_ranges(placement, ids, initiator_node_id)) {
        const auto record =
            std::ranges::find_if(records, [&](const NodeRecord& item) { return item.node_id == range.node_id; });
        const auto& name = record == records.end() || record->name.empty() ? range.node_id : record->name;
        output << name << " | ";
        if (range.range.count() == 0U) {
            output << "—";
        } else {
            output << range.range.first << "–" << (range.range.end - 1U);
        }
        output << '\n';
    }

    output << "Прогноз скорости: ";
    if (placement.predicted_tok_s > 0.0) {
        output << std::fixed << std::setprecision(2) << placement.predicted_tok_s << " т/с";
    } else {
        output << "недоступен";
    }
    output << '\n';
    return output.str();
}

}  // namespace swarm::initiator::autopilot::detail
