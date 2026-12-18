#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "registry/node_registry.hpp"

namespace swarm::initiator::autopilot::detail {

struct MemoryVerificationFailure {
    std::string node_id;
    types::ErrorCode code = types::ErrorCode::ProtocolError;
    std::string reason;
};

[[nodiscard]] inline std::optional<MemoryVerificationFailure> verify_memory_telemetry(
    const std::vector<std::string>& expected_node_ids, const std::vector<NodeRecord>& nodes,
    std::uint64_t deployment_id) {
    for (const auto& node_id : expected_node_ids) {
        const auto node = std::find_if(nodes.begin(), nodes.end(),
                                       [&node_id](const NodeRecord& record) { return record.node_id == node_id; });
        if (node == nodes.end()) {
            return MemoryVerificationFailure{node_id, types::ErrorCode::ProtocolError, "node_missing"};
        }

        const auto& observed = node->observed;
        if (observed.memory_deployment_id != deployment_id) {
            return MemoryVerificationFailure{node_id, types::ErrorCode::CgroupUnavailable, "stale_memory_telemetry"};
        }
        if (!observed.memory_limit_bytes.has_value() || !observed.memory_peak_bytes.has_value()) {
            return MemoryVerificationFailure{node_id, types::ErrorCode::CgroupUnavailable,
                                             "memory_telemetry_incomplete"};
        }
        if (*observed.memory_limit_bytes == 0 || *observed.memory_peak_bytes > *observed.memory_limit_bytes ||
            (observed.memory_current_bytes.has_value() &&
             *observed.memory_current_bytes > *observed.memory_limit_bytes)) {
            return MemoryVerificationFailure{node_id, types::ErrorCode::InsufficientMemory, "memory_limit_exceeded"};
        }
    }
    return std::nullopt;
}

}  // namespace swarm::initiator::autopilot::detail
