#pragma once  // NOLINT(llvm-header-guard)

#include <chrono>
#include <cstdint>
#include <optional>
#include <string_view>

#include "registry/rpc_state.hpp"

namespace swarm::initiator {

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

// Node lifecycle state (FT-2.3.1 "Node states").
enum class NodeState : std::uint8_t {
    Connected,
    InComposition,
    Exit,
    Unavailable,
};

[[nodiscard]] constexpr std::string_view to_string(NodeState state) {
    switch (state) {
        case NodeState::Connected:
            return "connected";
        case NodeState::InComposition:
            return "in_composition";
        case NodeState::Exit:
            return "exit";
        case NodeState::Unavailable:
            return "unavailable";
    }
    return "unavailable";  // unreachable; silences -Wreturn-type
}

[[nodiscard]] constexpr std::optional<NodeState> parse_node_state(std::string_view text) {
    if (text == "connected") {
        return NodeState::Connected;
    }
    if (text == "in_composition") {
        return NodeState::InComposition;
    }
    if (text == "exit") {
        return NodeState::Exit;
    }
    if (text == "unavailable") {
        return NodeState::Unavailable;
    }
    return std::nullopt;
}

// Model lifecycle state (FT-2.2 "Model state").
enum class ModelState : std::uint8_t {
    NotStarted,
    Placing,
    Ready,
    Responding,
    WaitingRebuild,
};

[[nodiscard]] constexpr std::string_view to_string(ModelState state) {
    switch (state) {
        case ModelState::NotStarted:
            return "not_started";
        case ModelState::Placing:
            return "placing";
        case ModelState::Ready:
            return "ready";
        case ModelState::Responding:
            return "responding";
        case ModelState::WaitingRebuild:
            return "waiting_rebuild";
    }
    return "not_started";  // unreachable; silences -Wreturn-type
}

[[nodiscard]] constexpr std::optional<ModelState> parse_model_state(std::string_view text) {
    if (text == "not_started") {
        return ModelState::NotStarted;
    }
    if (text == "placing") {
        return ModelState::Placing;
    }
    if (text == "ready") {
        return ModelState::Ready;
    }
    if (text == "responding") {
        return ModelState::Responding;
    }
    if (text == "waiting_rebuild") {
        return ModelState::WaitingRebuild;
    }
    return std::nullopt;
}

enum class Phase : std::uint8_t {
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

[[nodiscard]] constexpr std::string_view to_string(Phase phase) {
    switch (phase) {
        case Phase::Join:
            return "join";
        case Phase::Heartbeat:
            return "heartbeat";
        case Phase::RpcStart:
            return "rpc_start";
        case Phase::ModelLoad:
            return "model_load";
    }
    return "join";  // unreachable; silences -Wreturn-type
}

[[nodiscard]] constexpr std::optional<Phase> parse_phase(std::string_view text) {
    if (text == "join") {
        return Phase::Join;
    }
    if (text == "heartbeat") {
        return Phase::Heartbeat;
    }
    if (text == "rpc_start") {
        return Phase::RpcStart;
    }
    if (text == "model_load") {
        return Phase::ModelLoad;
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
// Bound to a deployment_id: a verification from one deployment is not valid
// for another (§5.1: verification runs on every attempt, deployment_id is
// incremented each time).
struct VerifiedLayers {
    std::uint64_t deployment_id = kNoDeployment;
    LayerRange range;

    friend constexpr bool operator==(const VerifiedLayers&, const VerifiedLayers&) = default;
};

// Agent-reported measurements (architecture §7.4). Zero means "not measured".
// The "work share" column of FT-2.3 is derived from verified_layers via
// NodeRegistry::work_share(), not stored here.
struct Measurements {
    std::uint32_t rtt_us = 0;
    std::uint64_t bandwidth_bps = 0;
    double cpu_score = 0.0;
};

// Static, reported at registration (§6.1 caps).
struct NodeCaps {
    unsigned int cores = 0;
    std::uint64_t memory_bandwidth_bps = 0;
};

struct DesiredState {
    std::uint64_t deployment_id = kNoDeployment;
    std::optional<LayerRange> layers;
};

struct ObservedState {
    std::uint64_t deployment_id = kNoDeployment;
    RpcState rpc_state = RpcState::Stopped;
    std::optional<LayerRange> layers;
    Measurements measurements;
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
};

}  // namespace swarm::initiator