#pragma once

#include <algorithm>
#include <cstdint>
#include <map>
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

// min_observed_seq optionally requires a heartbeat observed strictly after
// the recorded seq (used to prove neighbor memory telemetry is fresh after
// the Verify trial generation).
[[nodiscard]] inline std::optional<MemoryVerificationFailure> verify_memory_telemetry(
    const std::vector<std::string>& expected_node_ids, const std::vector<NodeRecord>& nodes,
    std::uint64_t deployment_id, const std::map<std::string, std::uint64_t>& min_observed_seq = {}) {
    for (const auto& node_id : expected_node_ids) {
        const auto node =
            std::ranges::find_if(nodes, [&node_id](const NodeRecord& record) { return record.node_id == node_id; });
        if (node == nodes.end()) {
            return MemoryVerificationFailure{
                .node_id = node_id, .code = types::ErrorCode::ProtocolError, .reason = "node_missing"};
        }

        const auto& observed = node->observed;
        if (const auto fresh = min_observed_seq.find(node_id);
            fresh != min_observed_seq.end() && observed.seq <= fresh->second) {
            return MemoryVerificationFailure{.node_id = node_id,
                                             .code = types::ErrorCode::CgroupUnavailable,
                                             .reason = "stale_heartbeat_after_generation"};
        }
        if (observed.memory_deployment_id != deployment_id) {
            return MemoryVerificationFailure{
                .node_id = node_id, .code = types::ErrorCode::CgroupUnavailable, .reason = "stale_memory_telemetry"};
        }
        if (!observed.memory_limit_bytes.has_value() || !observed.memory_peak_bytes.has_value()) {
            return MemoryVerificationFailure{.node_id = node_id,
                                             .code = types::ErrorCode::CgroupUnavailable,
                                             .reason = "memory_telemetry_incomplete"};
        }
        if (*observed.memory_limit_bytes == 0 || *observed.memory_peak_bytes > *observed.memory_limit_bytes ||
            (observed.memory_current_bytes.has_value() &&
             *observed.memory_current_bytes > *observed.memory_limit_bytes)) {
            return MemoryVerificationFailure{
                .node_id = node_id, .code = types::ErrorCode::InsufficientMemory, .reason = "memory_limit_exceeded"};
        }
    }
    return std::nullopt;
}

}  // namespace swarm::initiator::autopilot::detail
