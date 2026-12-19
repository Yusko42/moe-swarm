#pragma once  // NOLINT(llvm-header-guard)

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "types/types.hpp"

namespace swarm::initiator {

using types::ModelState;
using types::NodeState;
using types::RpcState;

enum class NodeRole : std::uint8_t {
    Initiator,
    Neighbor,
};

[[nodiscard]] constexpr std::string_view to_string(NodeRole role) {
    switch (role) {
        case NodeRole::Initiator:
            return "initiator";
        case NodeRole::Neighbor:
            return "neighbor";
    }
    return "neighbor";  // unreachable; silences -Wreturn-type
}

[[nodiscard]] constexpr std::optional<NodeRole> parse_node_role(std::string_view text) {
    if (text == "initiator") {
        return NodeRole::Initiator;
    }
    if (text == "neighbor") {
        return NodeRole::Neighbor;
    }
    return std::nullopt;
}

// Network operations use separate timeouts from autopilot deployment phases.
enum class OperationPhase : std::uint8_t {
    Join,
    Heartbeat,
    RpcStart,
    ModelLoad,
};

// For for_availability
enum class AvailabilityContext : std::uint8_t {
    Ready,
    Deploying,
};

[[nodiscard]] constexpr std::string_view to_string(OperationPhase phase) {
    switch (phase) {
        case OperationPhase::Join:
            return "join";
        case OperationPhase::Heartbeat:
            return "heartbeat";
        case OperationPhase::RpcStart:
            return "rpc_start";
        case OperationPhase::ModelLoad:
            return "model_load";
    }
    return "join";  // unreachable; silences -Wreturn-type
}

[[nodiscard]] constexpr std::optional<OperationPhase> parse_operation_phase(std::string_view text) {
    if (text == "join") {
        return OperationPhase::Join;
    }
    if (text == "heartbeat") {
        return OperationPhase::Heartbeat;
    }
    if (text == "rpc_start") {
        return OperationPhase::RpcStart;
    }
    if (text == "model_load") {
        return OperationPhase::ModelLoad;
    }
    return std::nullopt;
}

// "Скорость одного ПК" measurement modes: RAM-only vs. RAM+SSD.
enum class BaseMeasurementMode : std::uint8_t {
    RamOnly,
    RamAndSsd,
};

[[nodiscard]] constexpr std::string_view to_string(BaseMeasurementMode mode) {
    switch (mode) {
        case BaseMeasurementMode::RamOnly:
            return "ram_only";
        case BaseMeasurementMode::RamAndSsd:
            return "ram_and_ssd";
    }
    return "ram_only";  // unreachable; silences -Wreturn-type
}

[[nodiscard]] constexpr std::optional<BaseMeasurementMode> parse_base_measurement_mode(std::string_view text) {
    if (text == "ram_only") {
        return BaseMeasurementMode::RamOnly;
    }
    if (text == "ram_and_ssd") {
        return BaseMeasurementMode::RamAndSsd;
    }
    return std::nullopt;
}

// Contiguous layer range [first, end). Empty when first >= end, which means
// the node holds no layers (model not started or not in composition).
struct LayerRange {
    std::uint32_t first = 0;
    std::uint32_t end = 0;

    [[nodiscard]] constexpr bool empty() const { return first >= end; }
    [[nodiscard]] constexpr std::uint32_t count() const { return empty() ? 0 : end - first; }

    friend constexpr bool operator==(const LayerRange&, const LayerRange&) = default;
};

// Sentinel value for DesiredState/ObservedState.deployment_id: no deployment.
inline constexpr std::uint64_t kNoDeployment = 0;

// Placement verification result recorded after model load (autopilot).
// Each attempt increments deployment_id and requires a fresh verification.
struct VerifiedLayers {
    std::uint64_t deployment_id = kNoDeployment;
    LayerRange range;

    friend constexpr bool operator==(const VerifiedLayers&, const VerifiedLayers&) = default;
};

// Agent-reported measurements. Zero means "not measured".
// NodeRegistry::work_share() derives the work share from verified_layers.
struct Measurements {
    std::uint32_t rtt_us = 0;
    std::uint64_t bandwidth_bps = 0;
    double cpu_score = 0.0;
};

// Static capabilities reported in the caps field at registration.
struct NodeCaps {
    unsigned int cores = 0;
    std::uint64_t memory_bandwidth_bps = 0;
};

struct RpcLaunchParameters {
    types::Bytes mem_limit_bytes = 0;
    std::uint32_t rpc_mem_mib = 0;
    std::uint32_t threads = 0;
    std::chrono::milliseconds deadline{15000};

    friend bool operator==(const RpcLaunchParameters&, const RpcLaunchParameters&) = default;
};

struct DesiredState {
    std::uint64_t deployment_id = kNoDeployment;
    std::optional<LayerRange> layers;
    types::Action action = types::Action::Measure;
    std::optional<RpcLaunchParameters> rpc;
    // Transitional until the command-result handshake is removed in the next patch.
    std::uint64_t command_id = 0;
};

enum class CommandResultStatus : std::uint8_t {
    Accepted,
    Running,
    Succeeded,
    Failed,
};

[[nodiscard]] constexpr std::string_view to_string(CommandResultStatus status) {
    switch (status) {
        case CommandResultStatus::Accepted:
            return "accepted";
        case CommandResultStatus::Running:
            return "running";
        case CommandResultStatus::Succeeded:
            return "succeeded";
        case CommandResultStatus::Failed:
            return "failed";
    }
    return "failed";
}

[[nodiscard]] constexpr std::optional<CommandResultStatus> parse_command_result_status(std::string_view text) {
    if (text == "accepted") {
        return CommandResultStatus::Accepted;
    }
    if (text == "running") {
        return CommandResultStatus::Running;
    }
    if (text == "succeeded") {
        return CommandResultStatus::Succeeded;
    }
    if (text == "failed") {
        return CommandResultStatus::Failed;
    }
    return std::nullopt;
}

struct CommandResult {
    std::uint64_t command_id = 0;
    CommandResultStatus status = CommandResultStatus::Accepted;
    std::optional<std::string> error;
};

struct ObservedState {
    std::uint64_t deployment_id = kNoDeployment;
    RpcState rpc_state = RpcState::Stopped;
    std::uint16_t rpc_port = 0;
    std::uint64_t seq = 0;

    Measurements measurements;

    std::optional<int> progress_pct;
    std::optional<std::uint64_t> rpc_memory_current_bytes;
    std::optional<std::string> last_error;

    // Cgroup memory telemetry from the heartbeat. Values are valid only for
    // memory_deployment_id; a new deployment must report fresh metrics.
    std::optional<std::uint64_t> memory_current_bytes;
    std::optional<std::uint64_t> memory_limit_bytes;
    std::optional<std::uint64_t> memory_peak_bytes;
    std::uint64_t memory_deployment_id = kNoDeployment;

    std::vector<CommandResult> command_results;
    std::chrono::steady_clock::time_point last_seen{};
};

// "Скорость одного ПК" cache (S1), captured once per swarm lifetime.
struct BaseMeasurement {
    BaseMeasurementMode mode = BaseMeasurementMode::RamOnly;
    double prompt_tps = 0.0;
    double gen_tps = 0.0;
    std::chrono::steady_clock::time_point captured_at{};
};

// Result of NodeRegistry::observe(). Ok when the observation was stored
// and matches the desired deployment (or no deployment is desired).
// VersionMismatch when the observation was stored but its deployment_id
// differs from desired; the registry keeps the record as reported.
enum class ObserveResult : std::uint8_t {
    Ok,
    VersionMismatch,
    UnknownNode,
    Stale,  // seq <= last known seq
};

}  // namespace swarm::initiator
