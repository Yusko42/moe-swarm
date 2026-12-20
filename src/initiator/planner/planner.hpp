#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <tl/expected.hpp>
#include <vector>

#include "model_profile.hpp"
#include "planner/prediction.hpp"
#include "types/types.hpp"

namespace swarm::planner {

struct RpcShare {
    types::NodeId node_id;
    std::uint16_t layers;
    types::Bytes weights_bytes;  // Block weights. Output tensors are reserved separately on main_gpu.
    types::Bytes kv_bytes;
    std::uint32_t rpc_mem_mib;

    friend bool operator==(const RpcShare&, const RpcShare&) = default;
};

struct Placement {
    std::uint16_t n_layers_total = 0;
    // Number of repeating block layers offloaded to RPC devices. Launch
    // arguments add the output layer unit on top (llama.cpp counts the output
    // layer in -ngl; see build_args()).
    std::uint16_t n_gpu_layers = 0;
    std::uint16_t cpu_layers = 0;
    std::vector<RpcShare> rpc;
    // Repeating block layer shares per RPC device. Launch arguments increment
    // the last weight by one for the output-layer unit.
    std::vector<std::uint32_t> tensor_split;
    std::uint16_t main_gpu = 0;  // Index into rpc. Ignored for a CPU-only plan.
    // RPC node that hosts the output layer. nullopt means the initiator (CPU).
    // In llama.cpp with -ngl > 0 the output layer always goes to the last RPC
    // device of the split.
    std::optional<types::NodeId> output_node_id;
    types::Bytes initiator_budget_bytes = 0;  // Available for block and pinned weights after KV and reserves.
    types::Bytes pinned_bytes = 0;            // All nonblock tensors reserved on the initiator.
    double predicted_tok_s = 0;               // Zero when the estimate is unavailable.
    std::vector<double> work_share;           // Initiator, then rpc in device order. Empty without an estimate.

    friend bool operator==(const Placement&, const Placement&) = default;
};

struct RpcNode {
    types::NodeId node_id{};
    types::Bytes memory_limit_bytes = 0;
    types::NodeState state = types::NodeState::Idle;
    types::BandwidthBps bandwidth_Bps = 0;
    types::RttUs rtt_us = 0;
    std::uint32_t cpu_cores = 0;
    types::BandwidthBps mem_bw_Bps = 0;
    types::CpuScore cpu_score = 0;
};

struct NodeSet {
    types::Bytes initiator_memory_limit_bytes = 0;
    std::vector<RpcNode> rpc;  // In engine device order. Idle and assigned neighbors are eligible.
    types::BandwidthBps initiator_mem_bw_Bps = 0;
};

// Which nodes may receive layers. FT-1 p.6.1 / FT-4 p.3.5 (v0.6): every
// connected, available node takes part; reserve nodes are not used.
// NodeState::Assigned means "already holds verified layers" and is only
// reachable after a successful deployment, so it must not gate the first
// placement or a rebuild.
// Excluded: Joining / Measuring (not measured yet), Leaving / Left (FT-6),
// Lost (FT-1 p.6.2, p.6.6), Rejected (incompatible).
// Consumers (autopilot, tests) must use this predicate instead of copying it.
[[nodiscard]] constexpr bool eligible_for_layers(types::NodeState state) {
    switch (state) {
        case types::NodeState::Idle:
        case types::NodeState::Assigned:
            return true;
        default:
            return false;
    }
}

struct ComputeReserve {
    types::Bytes initiator_bytes;  // Includes the initiator's input buffer.
    types::Bytes rpc_bytes;
};

struct Settings {
    static constexpr types::Bytes kMiB = types::Bytes{1} << 20U;

    types::Bytes initiator_swarm_bytes = 60 * kMiB;
    types::Bytes rpc_swarm_bytes = 50 * kMiB;
    types::Bytes initiator_engine_base_bytes = 350 * kMiB;
    types::Bytes rpc_engine_base_bytes = 150 * kMiB;
    types::Bytes initiator_page_cache_bytes = 512 * kMiB;
    std::uint32_t ubatch = 256;
    std::map<std::uint32_t, ComputeReserve> compute_by_ubatch{
        {128, {300 * kMiB, 150 * kMiB}}, {256, {450 * kMiB, 225 * kMiB}}, {512, {600 * kMiB, 300 * kMiB}}};
    std::uint32_t rpc_passes = 2;
    std::optional<PredictionProfile> prediction = std::nullopt;
};

struct PlanError {
    types::ErrorCode code;
    types::Bytes provided_bytes = 0;
    std::optional<types::Bytes> required_bytes = std::nullopt;  // Conservative estimate when available.

    friend bool operator==(const PlanError&, const PlanError&) = default;
};

[[nodiscard]] tl::expected<Placement, PlanError> plan(const ModelProfile& model, const NodeSet& nodes,
                                                      const Settings& settings);

}  // namespace swarm::planner